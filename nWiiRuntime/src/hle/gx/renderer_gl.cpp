#include "runtime/env.h"
#include "runtime/gl_counters.h"
#include "runtime/hitch.h"
#include "runtime/cpu_context.h"
#include "runtime/gx/fifo_parser.h"
#include "runtime/gx/renderer.h"
#include "runtime/gx/tev_shader_gen.h"
#include "runtime/gx_state.h"
#include "runtime/texture_cache_gl.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "runtime/gl_api.h"
#include "runtime/pack_frame.h"
#ifdef __ANDROID__
extern "C" void *SDL_GL_GetProcAddress(const char *proc);  // SDL, linked by the app
#else
// Desktop GL (PC build): no program binaries, no persistent mapped rings.
#ifndef GL_PROGRAM_BINARY_RETRIEVABLE_HINT
#define GL_PROGRAM_BINARY_RETRIEVABLE_HINT 0x8257
#define GL_PROGRAM_BINARY_LENGTH 0x8741
static inline void glProgramParameteri(GLuint, GLenum, GLint) {}
static inline void glProgramBinary(GLuint, GLenum, const void *, GLsizei) {}
static inline void glGetProgramBinary(GLuint, GLsizei, GLsizei *, GLenum *, void *) {}
#endif
#ifndef GL_APIENTRYP
#define GL_APIENTRYP APIENTRYP
#endif
#ifdef _MSC_VER
#define __builtin_expect(x, y) (x)
#endif
#include <SDL.h>
// glad here is GL 3.1: glDrawElementsBaseVertex (3.2) is not loaded by it.
static void nwii_DrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type,
                                        const void *indices, GLint base) {
  using Fn = void(APIENTRYP)(GLenum, GLsizei, GLenum, const void *, GLint);
  static Fn fn = (Fn)SDL_GL_GetProcAddress("glDrawElementsBaseVertex");
  if (!fn) {  // rebase the indices by hand
    static bool said = false;
    if (!said) { said = true; std::fprintf(stderr, "[GL] no glDrawElementsBaseVertex\n"); }
    std::vector<uint16_t> idx(count);
    GLint buf = 0;
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &buf);
    if (buf) {
      glGetBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)indices, count * 2, idx.data());
    } else {
      std::memcpy(idx.data(), indices, count * 2);
    }
    std::vector<uint32_t> idx32(count);
    for (GLsizei i = 0; i < count; ++i) idx32[i] = idx[i] + base;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glDrawElements(mode, count, GL_UNSIGNED_INT, idx32.data());
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buf);
    return;
  }
  fn(mode, count, type, indices, base);
}
#undef glDrawElementsBaseVertex
#define glDrawElementsBaseVertex nwii_DrawElementsBaseVertex
#endif
#include <string>
#include <unordered_map>
#include <vector>
#include "runtime/config.h"
#include <tuple>
#include <filesystem>
#include <thread>
#include <condition_variable>
#include <mutex>
namespace nwii::runtime::hle { extern uint32_t g_tex_decodes; }

namespace nwii::runtime {
extern MMU *g_mmu;
extern CPUContext *g_ctx_ptr;
} // namespace nwii::runtime

void GX_GetClearColor(unsigned char rgba[4]);

extern uint64_t g_stat_frames;

namespace nwii::runtime::gx {

static constexpr int kEfbWidth = 640, kEfbHeight = 528; // as on the console (GX pixels)

// EFB scaling written with Nemotron Ultra: everything addressing the GL
// EFB multiplies GX pixel coordinates by the scale; textures the game reads
// (EFB copies) stay at their GX size.
int nwii_efb_scale() {
  static const int scale = [] {
    const char *e = NWII_GETENV("NWII_EFB_SCALE");
    return std::clamp(e ? std::atoi(e) : 1, 1, 3);
  }();
  return scale;
}
static inline int ScaledEfbWidth() { return kEfbWidth * nwii_efb_scale(); }
static inline int ScaledEfbHeight() { return kEfbHeight * nwii_efb_scale(); }

static bool gx_trace() {
  static bool t = NWII_GETENV("NWII_GXTRACE") != nullptr;
  return t;
}

struct GLShader {
  GLuint id;
  GLint uTex[8];
  GLint uTevKColor;
  GLint uTevColor;
  GLint uProjMtx;
  GLint uDepth; // viewport depth: (farZ, zRange) / 2^24
  GLint uMatColor, uAmbColor, uChanCtrl;
  GLint uLightCol, uLightPos, uLightDir, uLightCosAtt, uLightDistAtt;
  GLint uDstAlpha;
  GLint uLodBias; // float[8]: GX TexMode0 LOD bias per tex map
};
static std::unordered_map<uint64_t, GLShader> s_shader_cache;

uint64_t g_stat_hash0 = 0;
uint64_t g_stat_shaders = 0;

struct BatchVertex {
  float x, y, z;
  float r, g, b, a;
  float nx, ny, nz;
  // XF texgen outputs (s, t, q); the fragment shader divides by q.
  float tc[8][3];
};

// Vertices are streamed packed, with only the attributes the batch's state
// reads: position (3 floats), colour (4 normalised bytes), the normal only
// when a colour channel is lit, and only the first numTexGens texcoords.
// The full 136-byte BatchVertex made ~12 MB a frame in a race, copied once
// by us and again by the Mali driver in glBufferData (44% of the render
// thread); packed it is 28-52 bytes for most draws. Attributes left out read
// the generic value: normal (0,0,0), texcoord (0,0,1).
static std::vector<uint8_t> s_batch_bytes;
static size_t s_batch_used = 0;   // bytes written
static size_t s_batch_verts = 0;  // vertices written
static std::vector<uint16_t> s_batch_idx;  // indices, relative to the batch start
static size_t s_batch_nidx = 0;
static uint64_t s_ds_verts = 0, s_ds_idx = 0;  // NWII_DRAWSTAT: vertices / indices drawn
static uint32_t s_layout = 0;     // bit 0: normal; bits 1-4: texcoord count
static uint32_t s_stride = 16;

static uint32_t CurrentLayout() {
  const bool lit = ((g_state.xf[0x00E] | g_state.xf[0x00F] | g_state.xf[0x010] |
                     g_state.xf[0x011]) & 2) != 0;
  const uint32_t ntc = g_state.numTexGens > 8 ? 8 : g_state.numTexGens;
  return (lit ? 1u : 0u) | (ntc << 1);
}

static uint32_t LayoutStride(uint32_t layout) {
  return 16 + ((layout & 1) ? 12 : 0) + (layout >> 1) * 12;
}

static float BatchVertexZ(size_t i) {
  float z;
  std::memcpy(&z, &s_batch_bytes[i * s_stride + 8], 4);
  return z;
}
static float s_proj[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
static GLuint s_vao = 0, s_vbo = 0;
static GLShader s_active_shader = {0};
static float s_lod_bias[8]; // GX LOD bias per tex map, see GxLodBias

// Per-program uniform cache: a race frame has ~12k draws and each one used to
// re-upload every uniform (eight lights, five arrays) even when nothing
// changed; the driver cost of that dominated the render thread on Mali.
static std::unordered_map<GLuint, std::vector<std::vector<uint8_t>>> s_ucache;
static GLuint s_uc_prog = 0;
static std::vector<std::vector<uint8_t>> *s_uc_cur = nullptr;
// NWII_DRAWSTAT: uniform uploads, their bytes, and GL draws preceded by one.
static uint64_t s_ds_unif = 0, s_ds_unif_bytes = 0, s_ds_unif_draws = 0;
static bool s_ds_unif_dirty = false;
static bool UniformChanged(GLuint prog, GLint loc, const void *data, size_t bytes) {
  if (loc < 0)
    return false;
  if (!s_uc_cur || s_uc_prog != prog) {
    s_uc_cur = &s_ucache[prog];
    s_uc_prog = prog;
  }
  if ((size_t)loc >= s_uc_cur->size())
    s_uc_cur->resize((size_t)loc + 1);
  auto &v = (*s_uc_cur)[(size_t)loc];
  if (v.size() == bytes && std::memcmp(v.data(), data, bytes) == 0)
    return false;
  v.assign((const uint8_t *)data, (const uint8_t *)data + bytes);
  ++s_ds_unif;
  s_ds_unif_bytes += bytes;
  s_ds_unif_dirty = true;
  return true;
}

static GLuint CompileShader(const char *vs, const char *fs) {
  GLuint v = glCreateShader(GL_VERTEX_SHADER);
  glShaderSource(v, 1, &vs, nullptr);
  glCompileShader(v);

  GLuint f = glCreateShader(GL_FRAGMENT_SHADER);
  glShaderSource(f, 1, &fs, nullptr);
  glCompileShader(f);

  GLuint p = glCreateProgram();
  glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
  glAttachShader(p, v);
  glAttachShader(p, f);
  glLinkProgram(p);

  GLint linked = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &linked);
  if (!linked) {
    static int reports = 0;
    if (reports++ < 8) {
      char log[1024] = {0};
      GLsizei n = 0;
      glGetShaderInfoLog(f, sizeof(log) - 1, &n, log);
      if (!n)
        glGetProgramInfoLog(p, sizeof(log) - 1, &n, log);
      printf("[SHADER] link failed: %s\n", log);
      std::fflush(stdout);
    }
  }

  glDeleteShader(v);
  glDeleteShader(f);
  return p;
}

// Persistent program-binary cache (<game dir>/../shadercache.bin): a race
// intro compiled ~140 TEV programs, stalling frames for up to 2.4 s, on every
// run. Programs linked once are stored with glGetProgramBinary (read on the
// render thread, written by a small thread) and recreated with glProgramBinary
// on the next run. The header holds GL_RENDERER/GL_VERSION, so a driver update
// starts a new file. NWII_NOSHADERCACHE=1 disables; NWII_SHADERWARM=N creates
// up to N cached programs per frame ahead of use. Written with Nemotron Ultra.
struct ShaderCacheHeader {
  uint32_t magic = 0x4E574943;  // 'NWIC'
  uint32_t version = 7;  // bump on any shader-source change. 6: per-channel light funcs, 7: uLodBias
  char renderer[256] = {0};
  char version_str[256] = {0};
};
struct ShaderCacheEntry {
  uint64_t hash;
  uint32_t format;
  uint32_t size;
};
static std::unordered_map<uint64_t, std::pair<GLenum, std::vector<uint8_t>>> s_shader_bin;
static std::mutex s_sc_mutex;
static std::condition_variable s_sc_cv;
static std::vector<std::tuple<uint64_t, GLenum, std::vector<uint8_t>>> s_sc_pending;
static bool s_sc_on = false;

static std::string ShaderCachePath() {
  return (std::filesystem::path(nwii::runtime::Config::get().game_dir).parent_path() /
          "shadercache.bin").string();
}

static void ShaderCacheInit() {
  static bool done = false;
  if (done) return;
  done = true;
  if (NWII_GETENV("NWII_NOSHADERCACHE")) return;
  ShaderCacheHeader want;
  if (const char *r = (const char *)glGetString(GL_RENDERER))
    std::strncpy(want.renderer, r, sizeof(want.renderer) - 1);
  if (const char *v = (const char *)glGetString(GL_VERSION))
    std::strncpy(want.version_str, v, sizeof(want.version_str) - 1);
  const std::string path = ShaderCachePath();
  bool valid = false;
  if (std::FILE *f = std::fopen(path.c_str(), "rb")) {
    ShaderCacheHeader h;
    valid = std::fread(&h, sizeof h, 1, f) == 1 && h.magic == want.magic &&
            h.version == want.version && std::memcmp(h.renderer, want.renderer, 256) == 0 &&
            std::memcmp(h.version_str, want.version_str, 256) == 0;
    ShaderCacheEntry e;
    while (valid && std::fread(&e, sizeof e, 1, f) == 1 && e.size && e.size < (4u << 20)) {
      std::vector<uint8_t> b(e.size);
      if (std::fread(b.data(), 1, e.size, f) != e.size) break;
      s_shader_bin[e.hash] = {(GLenum)e.format, std::move(b)};
    }
    std::fclose(f);
  }
  if (!valid) {
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fwrite(&want, sizeof want, 1, f);
    std::fclose(f);
  }
  printf("[SHADERCACHE] %zu programs loaded from %s\n", s_shader_bin.size(), path.c_str());
  s_sc_on = true;
  std::thread([path] {
    for (;;) {
      std::vector<std::tuple<uint64_t, GLenum, std::vector<uint8_t>>> batch;
      {
        std::unique_lock<std::mutex> lk(s_sc_mutex);
        s_sc_cv.wait(lk, [] { return !s_sc_pending.empty(); });
        batch.swap(s_sc_pending);
      }
      if (std::FILE *f = std::fopen(path.c_str(), "ab")) {
        for (auto &[h, fmt, b] : batch) {
          const ShaderCacheEntry e{h, (uint32_t)fmt, (uint32_t)b.size()};
          std::fwrite(&e, sizeof e, 1, f);
          std::fwrite(b.data(), 1, b.size(), f);
        }
        std::fclose(f);
      }
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  }).detach();
}

// A program from the cache, or 0 (the entry is dropped when the driver
// rejects it).
static GLuint ShaderFromCache(uint64_t hash) {
  auto it = s_shader_bin.find(hash);
  if (it == s_shader_bin.end()) return 0;
  GLuint p = glCreateProgram();
  glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
  glProgramBinary(p, it->second.first, it->second.second.data(), (GLsizei)it->second.second.size());
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    glDeleteProgram(p);
    s_shader_bin.erase(it);
    return 0;
  }
  return p;
}

static void ShaderCacheStore(uint64_t hash, GLuint prog) {
  if (!s_sc_on || s_shader_bin.count(hash)) return;
  GLint len = 0;
  glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &len);
  if (len <= 0) return;
  std::vector<uint8_t> b((size_t)len);
  GLenum fmt = 0;
  glGetProgramBinary(prog, len, nullptr, &fmt, b.data());
  if (glGetError() != GL_NO_ERROR) return;
  s_shader_bin[hash] = {fmt, b};
  {
    std::lock_guard<std::mutex> lk(s_sc_mutex);
    s_sc_pending.emplace_back(hash, fmt, std::move(b));
  }
  s_sc_cv.notify_one();
}

static void InitShaderUniforms(GLShader &sh) {
  for (int i = 0; i < 8; i++) {
    sh.uTex[i] =
        glGetUniformLocation(sh.id, ("uTex" + std::to_string(i)).c_str());
  }
  sh.uTevKColor = glGetUniformLocation(sh.id, "uTevKColor[0]");
  if (sh.uTevKColor < 0)
    sh.uTevKColor = glGetUniformLocation(sh.id, "uTevKColor");
  sh.uTevColor = glGetUniformLocation(sh.id, "uTevColor[0]");
  if (sh.uTevColor < 0)
    sh.uTevColor = glGetUniformLocation(sh.id, "uTevColor");
  static const bool s_gxtrace3 = NWII_GETENV("NWII_GXTRACE") != nullptr;
  if (s_gxtrace3) {
    static int un = 0;
    if (un++ < 3)
      printf("[GXTRACE] uniforms: mvp=%d tevColor=%d tevKColor=%d\n",
             sh.uProjMtx, sh.uTevColor, sh.uTevKColor);
  }
  sh.uProjMtx = glGetUniformLocation(sh.id, "mvp");
  sh.uDepth = glGetUniformLocation(sh.id, "uDepth");
  sh.uMatColor = glGetUniformLocation(sh.id, "uMatColor[0]");
  sh.uAmbColor = glGetUniformLocation(sh.id, "uAmbColor[0]");
  sh.uChanCtrl = glGetUniformLocation(sh.id, "uChanCtrl[0]");
  sh.uLightCol = glGetUniformLocation(sh.id, "uLightCol[0]");
  sh.uLightPos = glGetUniformLocation(sh.id, "uLightPos[0]");
  sh.uLightDir = glGetUniformLocation(sh.id, "uLightDir[0]");
  sh.uLightCosAtt = glGetUniformLocation(sh.id, "uLightCosAtt[0]");
  sh.uLightDistAtt = glGetUniformLocation(sh.id, "uLightDistAtt[0]");
  sh.uDstAlpha = glGetUniformLocation(sh.id, "uDstAlpha");
  sh.uLodBias = glGetUniformLocation(sh.id, "uLodBias[0]");
  if (sh.uLodBias < 0)
    sh.uLodBias = glGetUniformLocation(sh.id, "uLodBias");
}

// EFB copy conversion mode (BP 0x52 control): which channel(s) the game asked
// for, encoded so the result samples the way the console's texture would
// (an I8 copy of red samples as rrrr, an A8 copy as aaaa, a depth copy as the
// requested bytes of Z24). -1 = plain RGBA, done with a blit.
static int EfbCopyMode(uint32_t ctrl, bool depth_src) {
  const uint32_t tp = (ctrl >> 3) & 0xF;
  const int real = (int)((tp >> 1) | ((tp & 1) << 3));
  if (depth_src)
    return 100 + real;
  if ((ctrl & 0x8000) && real < 4)
    return 50 + real; // intensity (Y) formats
  if (real == 6 || real == 5)
    return -1;
  return real;
}

static void EfbCopyConvert(GLuint dst_tex, GLsizei tw, GLsizei th, GLint sx0, GLint sy0,
                           GLint w, GLint h, int mode, bool rgb_only, GLint efb_fbo,
                           GLuint copy_fbo) {
  ++nwii::glc::g.convert;
  static GLuint prog = 0, vao = 0;
  static GLint u_rect = -1, u_mode = -1, u_src = -1, u_rgb = -1;
  if (!prog) {
#ifdef __ANDROID__
    const char *hdr = "#version 300 es\nprecision highp float;\nprecision highp int;\n";
#else
    const char *hdr = "#version 330 core\n";
#endif
    std::string vs = std::string(hdr) + R"(
uniform vec4 uRect;
out vec2 uv;
void main() {
    vec2 p = vec2((gl_VertexID == 1 || gl_VertexID == 3) ? 1.0 : 0.0,
                  (gl_VertexID >= 2) ? 1.0 : 0.0);
    uv = mix(uRect.xy, uRect.zw, p);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
    std::string fs = std::string(hdr) + R"(
uniform sampler2D uSrc;
uniform int uMode;
uniform int uRgbOnly;
in vec2 uv;
out vec4 o;
void main() {
    vec4 c = texture(uSrc, uv);
    if (uRgbOnly != 0) c.a = 1.0;
    if (uMode >= 100) {
        uint z = uint(clamp(c.r, 0.0, 1.0) * 16777215.0 + 0.5);
        float hi = float((z >> 16) & 255u) / 255.0;
        float mid = float((z >> 8) & 255u) / 255.0;
        float lo = float(z & 255u) / 255.0;
        int m = uMode - 100;
        if (m == 6) o = vec4(hi, mid, lo, 1.0);
        else if (m == 9) o = vec4(mid);
        else if (m == 10) o = vec4(lo);
        else if (m == 3) o = vec4(mid, mid, mid, hi);
        else if (m == 12) o = vec4(lo, lo, lo, mid);
        else if (m == 11) o = vec4(hi, hi, hi, mid);
        else if (m == 0) o = vec4(float((z >> 16) & 240u) / 255.0);
        else o = vec4(hi);
    } else if (uMode >= 50) {
        float y = clamp(dot(c.rgb, vec3(0.257, 0.504, 0.098)) + 16.0 / 255.0, 0.0, 1.0);
        o = (uMode - 50 >= 2) ? vec4(y, y, y, c.a) : vec4(y);
    } else if (uMode <= 1 || uMode == 8) o = vec4(c.r);
    else if (uMode <= 3) o = vec4(c.rrr, c.a);
    else if (uMode == 4) o = vec4(c.rgb, 1.0);
    else if (uMode == 7) o = vec4(c.a);
    else if (uMode == 9) o = vec4(c.g);
    else if (uMode == 10) o = vec4(c.b);
    else if (uMode == 11) o = vec4(c.rrr, c.g);
    else if (uMode == 12) o = vec4(c.ggg, c.b);
    else o = c;
}
)";
    prog = CompileShader(vs.c_str(), fs.c_str());
    u_rect = glGetUniformLocation(prog, "uRect");
    u_mode = glGetUniformLocation(prog, "uMode");
    u_src = glGetUniformLocation(prog, "uSrc");
    u_rgb = glGetUniformLocation(prog, "uRgbOnly");
    glGenVertexArrays(1, &vao);
  }

  // Source: the EFB's colour or depth texture.
  GLC_BINDFB(GL_FRAMEBUFFER, efb_fbo);
  GLint src = 0, type = 0;
  const GLenum att = mode >= 100 ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0;
  glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, att,
                                        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
  if (type == GL_TEXTURE)
    glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, att,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &src);
  if (!src)
    return;

  GLint prev_prog = 0, prev_vp[4], prev_tex = 0, prev_active = 0, prev_vao = 0;
  GLboolean prev_cmask[4], prev_dmask = GL_TRUE;
  glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
  glGetIntegerv(GL_VIEWPORT, prev_vp);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prev_vao);
  glGetBooleanv(GL_COLOR_WRITEMASK, prev_cmask);
  glGetBooleanv(GL_DEPTH_WRITEMASK, &prev_dmask);
  const GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST),
                  cull = glIsEnabled(GL_CULL_FACE), scis = glIsEnabled(GL_SCISSOR_TEST);
  glActiveTexture(GL_TEXTURE0);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
  // The draws' sampler object on unit 0 would override this texture's
  // NEAREST: filtering bit-packed EFB data gave coloured speckles.
  GLint prev_smp = 0;
  glGetIntegerv(GL_SAMPLER_BINDING, &prev_smp);
  glBindSampler(0, 0);

  GLC_BINDFB(GL_FRAMEBUFFER, copy_fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
  glViewport(0, 0, tw, th);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glDepthMask(GL_FALSE);
  GLC_USE_PROGRAM(prog);
  // Destination row 0 is the top of the source rectangle.
  const float ew = (float)ScaledEfbWidth(), eh = (float)ScaledEfbHeight();
  glUniform4f(u_rect, sx0 / ew, (sy0 + h) / eh, (sx0 + w) / ew, sy0 / eh);
  glUniform1i(u_mode, mode);
  glUniform1i(u_src, 0);
  glUniform1i(u_rgb, rgb_only ? 1 : 0);
  glBindTexture(GL_TEXTURE_2D, (GLuint)src);
  glBindVertexArray(vao);
  GLC_DRAW_ARRAYS(GL_TRIANGLE_STRIP, 0, 4);

  glBindVertexArray((GLuint)prev_vao);
  glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
  glBindSampler(0, (GLuint)prev_smp);
  glActiveTexture((GLenum)prev_active);
  GLC_USE_PROGRAM((GLuint)prev_prog);
  glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
  glColorMask(prev_cmask[0], prev_cmask[1], prev_cmask[2], prev_cmask[3]);
  glDepthMask(prev_dmask);
  if (blend) glEnable(GL_BLEND);
  if (depth) glEnable(GL_DEPTH_TEST);
  if (cull) glEnable(GL_CULL_FACE);
  if (scis) glEnable(GL_SCISSOR_TEST);
}

static void FlushBatch();
static void ApplyBlend();

// EFB pixel format change (BP 0x43): the console keeps the same 24 bits per
// pixel and reads them in the new layout, so RGB8 -> RGBA6 turns the low six
// bits of blue into alpha. MKWii builds its depth-of-field mask this way
// (Dolphin's "emulate format changes", which this game needs).
static void EfbReinterpret(uint32_t from, uint32_t to, int x, int y, int w, int h) {
  ++nwii::glc::g.reinterp;
  int type = -1;
  if ((from == 0 || from == 3) && to == 1)
    type = 0; // RGB8 -> RGBA6
  else if (from == 1 && (to == 0 || to == 3))
    type = 1; // RGBA6 -> RGB8
  if (NWII_GETENV("NWII_DUMPFRAME"))
    printf("[FMT] %u -> %u type=%d rect=%d,%d %ux%u\n", from, to, type, x, y, w, h);
  if (type < 0)
    return;
  static GLuint prog = 0, vao = 0, tmp_tex = 0, tmp_fbo = 0;
  static GLint u_type = -1, u_src = -1;
  if (!prog) {
#ifdef __ANDROID__
    const char *hdr = "#version 300 es\nprecision highp float;\nprecision highp int;\n";
#else
    const char *hdr = "#version 330 core\n";
#endif
    std::string vs = std::string(hdr) + R"(
out vec2 uv;
void main() {
    vec2 p = vec2((gl_VertexID == 1 || gl_VertexID == 3) ? 1.0 : 0.0,
                  (gl_VertexID >= 2) ? 1.0 : 0.0);
    uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
    std::string fs = std::string(hdr) + R"(
uniform sampler2D uSrc;
uniform int uType;
in vec2 uv;
out vec4 o;
void main() {
    vec4 c = texture(uSrc, uv);
    if (uType == 0) {
        ivec3 s = ivec3(round(clamp(c.rgb, 0.0, 1.0) * 255.0));
        ivec4 d = ivec4(s.r >> 2, ((s.r & 3) << 4) | (s.g >> 4),
                        ((s.g & 15) << 2) | (s.b >> 6), s.b & 63);
        o = vec4(d) / 63.0;
    } else {
        ivec4 s = ivec4(round(clamp(c, 0.0, 1.0) * 63.0));
        ivec3 d = ivec3((s.r << 2) | (s.g >> 4), ((s.g & 15) << 4) | (s.b >> 2),
                        ((s.b & 3) << 6) | s.a);
        o = vec4(vec3(d) / 255.0, 1.0);
    }
}
)";
    prog = CompileShader(vs.c_str(), fs.c_str());
    u_type = glGetUniformLocation(prog, "uType");
    u_src = glGetUniformLocation(prog, "uSrc");
    glGenVertexArrays(1, &vao);
    glGenTextures(1, &tmp_tex);
    glBindTexture(GL_TEXTURE_2D, tmp_tex);
    GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, GL_RGBA8, ScaledEfbWidth(), ScaledEfbHeight(), 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &tmp_fbo);
    GLC_BINDFB(GL_FRAMEBUFFER, tmp_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tmp_tex, 0);
  }
  FlushBatch();
  GLint efb_fbo = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &efb_fbo);
  GLint prev_prog = 0, prev_vp[4], prev_tex = 0, prev_active = 0, prev_vao = 0;
  glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
  glGetIntegerv(GL_VIEWPORT, prev_vp);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prev_vao);
  GLint prev_scis_box[4];
  glGetIntegerv(GL_SCISSOR_BOX, prev_scis_box);
  const GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST),
                  cull = glIsEnabled(GL_CULL_FACE), scis = glIsEnabled(GL_SCISSOR_TEST);
  GLboolean prev_dmask = GL_TRUE;
  glGetBooleanv(GL_DEPTH_WRITEMASK, &prev_dmask);
  glActiveTexture(GL_TEXTURE0);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
  // The draws' sampler object on unit 0 would override this texture's
  // NEAREST: filtering bit-packed EFB data gave coloured speckles.
  GLint prev_smp = 0;
  glGetIntegerv(GL_SAMPLER_BINDING, &prev_smp);
  glBindSampler(0, 0);

  const int S = nwii_efb_scale();
  const int gx = x * S;
  const int gy = (528 - (y + h)) * S;
  const int gw = w * S;
  const int gh = h * S;

  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  GLC_BINDFB(GL_READ_FRAMEBUFFER, (GLuint)efb_fbo);
  GLC_BINDFB(GL_DRAW_FRAMEBUFFER, tmp_fbo);
  GLC_BLITFB(gx, gy, gx + gw, gy + gh, gx, gy, gx + gw, gy + gh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  GLC_BINDFB(GL_FRAMEBUFFER, (GLuint)efb_fbo);
  const GLint ew = ScaledEfbWidth(), eh = ScaledEfbHeight();
  glViewport(0, 0, ew, eh);
  glEnable(GL_SCISSOR_TEST);
  glScissor(gx, gy, gw, gh);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glDepthMask(GL_FALSE);
  GLC_USE_PROGRAM(prog);
  glUniform1i(u_type, type);
  glUniform1i(u_src, 0);
  glBindTexture(GL_TEXTURE_2D, tmp_tex);
  glBindVertexArray(vao);
  GLC_DRAW_ARRAYS(GL_TRIANGLE_STRIP, 0, 4);

  glBindVertexArray((GLuint)prev_vao);
  glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
  glBindSampler(0, (GLuint)prev_smp);
  glActiveTexture((GLenum)prev_active);
  GLC_USE_PROGRAM((GLuint)prev_prog);
  glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
  glDepthMask(prev_dmask);
  if (blend) glEnable(GL_BLEND);
  if (depth) glEnable(GL_DEPTH_TEST);
  if (cull) glEnable(GL_CULL_FACE);
  glScissor(prev_scis_box[0], prev_scis_box[1], prev_scis_box[2], prev_scis_box[3]);
  if (scis) glEnable(GL_SCISSOR_TEST);
  else glDisable(GL_SCISSOR_TEST);
  ApplyBlend();
}

// Lazy EFB format changes. The game flips BP 0x43 between RGB8 and RGBA6
// ~15 times a race frame, often with nothing drawn in between; each
// EfbReinterpret is a full-EFB blit plus a full-screen pass (and on a tiler a
// render-pass break). s_efb_want is the encoding the eager path would have
// left the pixels in (0 = RGB8/Z24 layout, 1 = RGBA6), s_efb_enc the one
// they are in; MaterializeEfbFormat() converts only when the EFB is about to
// be drawn, cleared or copied. A round trip back to the same layout (exact:
// the conversions just move the 24 bits) costs nothing.
// NWII_EAGERFMT=1: convert at every change as before.
static uint32_t s_efb_enc = 0, s_efb_want = 0;
static int s_reint_n = 0;  // reinterpretations done (NWII_PASSLOG)
static void NoteEfbFormatChange(uint32_t from, uint32_t to) {
  static const bool s_eager = NWII_GETENV("NWII_EAGERFMT") != nullptr;
  if (s_eager) {
    EfbReinterpret(from, to, 0, 0, 640, 528);
    return;
  }
  if ((from == 0 || from == 3) && to == 1)
    s_efb_want = 1;
  else if (from == 1 && (to == 0 || to == 3))
    s_efb_want = 0;
}
// Region-limited (written with Gemini): the menus switch to RGB8 ~7 times a
// frame to draw and copy two 32x32 tiles, and each switch converted the whole
// EFB twice. Only the rect about to be drawn (scissor) or copied is converted;
// it is remembered as the "alt" rect in the other encoding and converted back
// when the other encoding is needed there again. NWII_FULLREINTERP=1: whole EFB.
static bool s_has_alt = false;
static int s_alt_x = 0, s_alt_y = 0, s_alt_w = 0, s_alt_h = 0;
static bool IsSameFmt(uint32_t a, uint32_t b) {
  if (a == b) return true;
  if ((a == 0 || a == 3) && (b == 0 || b == 3)) return true;
  return false;
}

static uint32_t GetAltEnc(uint32_t enc) {
  return (enc == 1) ? 0 : 1;
}

static bool RectInside(int rx, int ry, int rw, int rh, int ax, int ay, int aw, int ah) {
  return rx >= ax && ry >= ay && (rx + rw) <= (ax + aw) && (ry + rh) <= (ay + ah);
}

static bool RectIntersects(int rx, int ry, int rw, int rh, int ax, int ay, int aw, int ah) {
  return !(rx >= ax + aw || rx + rw <= ax || ry >= ay + ah || ry + rh <= ay);
}

static void RectUnion(int rx, int ry, int rw, int rh, int ax, int ay, int aw, int ah,
                      int &ux, int &uy, int &uw, int &uh) {
  int x0 = std::min(rx, ax);
  int y0 = std::min(ry, ay);
  int x1 = std::max(rx + rw, ax + aw);
  int y1 = std::max(ry + rh, ay + ah);
  ux = x0;
  uy = y0;
  uw = x1 - x0;
  uh = y1 - y0;
}

static void CurrentScissorRect(int &x, int &y, int &w, int &h) {
  const uint32_t tl = g_state.bp[0x20], br = g_state.bp[0x21];
  if (!tl && !br) {
    x = 0; y = 0; w = 640; h = 528;
    return;
  }
  const uint32_t off = g_state.bp[0x59];
  const int off_x = (int)(off & 0x3FF) * 2 - 342;
  const int off_y = (int)((off >> 10) & 0x3FF) * 2 - 342;
  const int x0 = (int)((tl >> 12) & 0xFFF) - 342 - off_x;
  const int y0 = (int)(tl & 0xFFF) - 342 - off_y;
  const int x1 = (int)((br >> 12) & 0xFFF) - 342 - off_x;
  const int y1 = (int)(br & 0xFFF) - 342 - off_y;
  if (x1 < x0 || y1 < y0) {
    x = 0; y = 0; w = 640; h = 528;
    return;
  }
  int cx0 = std::max(0, x0);
  int cy0 = std::max(0, y0);
  int cx1 = std::min(639, x1);
  int cy1 = std::min(527, y1);
  if (cx1 < cx0 || cy1 < cy0) {
    x = 0; y = 0; w = 640; h = 528;
    return;
  }
  x = cx0;
  y = cy0;
  w = cx1 - cx0 + 1;
  h = cy1 - cy0 + 1;
}

static void MaterializeEfbFormat(int x, int y, int w, int h) {
  static const bool s_noreinterp = NWII_GETENV("NWII_NOREINTERP") != nullptr;
  if (s_noreinterp) {  // diagnostic
    s_efb_enc = s_efb_want;
    return;
  }

  static const bool s_fullreinterp = NWII_GETENV("NWII_FULLREINTERP") != nullptr;
  if (s_fullreinterp) {
    x = 0; y = 0; w = 640; h = 528;
  }

  int x0 = std::max(0, x);
  int y0 = std::max(0, y);
  int x1 = std::min(640, x + w);
  int y1 = std::min(528, y + h);
  if (x1 <= x0 || y1 <= y0) return;
  x = x0; y = y0; w = x1 - x0; h = y1 - y0;

  if (!s_has_alt) {
    if (IsSameFmt(s_efb_enc, s_efb_want))
      return;
    EfbReinterpret(s_efb_enc, s_efb_want, x, y, w, h);
    ++s_reint_n;
    s_alt_x = x; s_alt_y = y; s_alt_w = w; s_alt_h = h;
    s_has_alt = true;
  } else {
    uint32_t alt_enc = GetAltEnc(s_efb_enc);
    if (IsSameFmt(s_efb_want, alt_enc)) {
      if (RectInside(x, y, w, h, s_alt_x, s_alt_y, s_alt_w, s_alt_h)) {
        return;
      } else {
        EfbReinterpret(alt_enc, s_efb_enc, s_alt_x, s_alt_y, s_alt_w, s_alt_h);
        int ux, uy, uw, uh;
        RectUnion(x, y, w, h, s_alt_x, s_alt_y, s_alt_w, s_alt_h, ux, uy, uw, uh);
        EfbReinterpret(s_efb_enc, s_efb_want, ux, uy, uw, uh);
        if (ux == 0 && uy == 0 && uw >= 640 && uh >= 528) {
          s_efb_enc = s_efb_want;
          s_has_alt = false;
        } else {
          s_alt_x = ux; s_alt_y = uy; s_alt_w = uw; s_alt_h = uh;
        }
      }
    } else if (IsSameFmt(s_efb_want, s_efb_enc)) {
      if (!RectIntersects(x, y, w, h, s_alt_x, s_alt_y, s_alt_w, s_alt_h)) {
        return;
      } else {
        EfbReinterpret(alt_enc, s_efb_enc, s_alt_x, s_alt_y, s_alt_w, s_alt_h);
        s_has_alt = false;
      }
    }
  }
}

static uint64_t s_ds_gl_draws; // GL draws issued (NWII_DRAWSTAT)

// Persistently mapped vertex and index rings (GL_EXT_buffer_storage,
// written with Gemini): no map/unmap/orphan per GL draw, ~1400 of them a
// race frame, inside the Mali driver. Each ring has 4 segments; a segment
// gets a fence when left and is waited on before reuse. NWII_NOPERSIST=1:
// the mapped rings as before.
#ifndef GL_MAP_PERSISTENT_BIT_EXT
#define GL_MAP_PERSISTENT_BIT_EXT 0x0040
#endif
#ifndef GL_MAP_COHERENT_BIT_EXT
#define GL_MAP_COHERENT_BIT_EXT 0x0080
#endif
#ifndef GL_DYNAMIC_STORAGE_BIT_EXT
#define GL_DYNAMIC_STORAGE_BIT_EXT 0x0100
#endif

typedef void (GL_APIENTRYP PFNGLBUFFERSTORAGEEXTPROC)(GLenum target, GLsizeiptr size, const void* data, GLbitfield flags);

struct PersistentRingBuffer {
  GLuint vbo = 0;
  uint8_t *mapped = nullptr;
  size_t total_size = 0;
  size_t seg_size = 0;
  size_t curr_seg = 0;
  size_t curr_off = 0;
  GLsync fences[4] = {};

  bool Init(GLenum target, size_t total_sz, size_t seg_sz, PFNGLBUFFERSTORAGEEXTPROC pfnBufferStorageEXT) {
    total_size = total_sz;
    seg_size = seg_sz;
    curr_seg = 0;
    curr_off = 0;
    glGenBuffers(1, &vbo);
    glBindBuffer(target, vbo);
    const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT;
    pfnBufferStorageEXT(target, (GLsizeiptr)total_size, nullptr, flags);
    mapped = (uint8_t *)glMapBufferRange(target, 0, (GLsizeiptr)total_size, flags);
    return mapped != nullptr;
  }

  size_t Alloc(size_t req_bytes, size_t align) {
    if (req_bytes > seg_size) return (size_t)-1;
    size_t off = (curr_off + align - 1) / align * align;
    size_t seg_end = (curr_seg + 1) * seg_size;
    if (off + req_bytes > seg_end) {
      if (fences[curr_seg]) {
        glDeleteSync(fences[curr_seg]);
      }
      fences[curr_seg] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);

      curr_seg = (curr_seg + 1) % 4;

      if (fences[curr_seg]) {
        glClientWaitSync(fences[curr_seg], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
        glDeleteSync(fences[curr_seg]);
        fences[curr_seg] = nullptr;
      }

      size_t seg_start = curr_seg * seg_size;
      off = (seg_start + align - 1) / align * align;
    }
    curr_off = off + req_bytes;
    return off;
  }
};

static void FlushBatch() {
  if (s_batch_verts == 0)
    return;
  ++s_ds_gl_draws;

  static const bool s_noindex = NWII_GETENV("NWII_NOINDEX") != nullptr;
  static const bool s_oldvbo = NWII_GETENV("NWII_OLDVBO") != nullptr;
  static const bool s_nopersist = NWII_GETENV("NWII_NOPERSIST") != nullptr;
  static PFNGLBUFFERSTORAGEEXTPROC pfnBufferStorageEXT =
      (PFNGLBUFFERSTORAGEEXTPROC)SDL_GL_GetProcAddress("glBufferStorageEXT");

  static PersistentRingBuffer s_vert_ring;
  static PersistentRingBuffer s_idx_ring;
  static bool s_persist_init = false;
  static bool s_persist_ok = false;
  static GLuint s_p_vaos[32] = {};

  if (!s_oldvbo && !s_nopersist && pfnBufferStorageEXT != nullptr) {
    if (!s_persist_init) {
      s_persist_init = true;
      if (s_vert_ring.Init(GL_ARRAY_BUFFER, 16u << 20, 4u << 20, pfnBufferStorageEXT) &&
          s_idx_ring.Init(GL_ELEMENT_ARRAY_BUFFER, 4u << 20, 1u << 20, pfnBufferStorageEXT)) {
        s_persist_ok = true;
      }
    }
  }

  GLint first = 0;
  size_t idx_off = 0;

  if (!s_oldvbo) {
    const size_t idx_bytes = s_noindex ? 0 : s_batch_nidx * sizeof(uint16_t);
    const bool use_persistent = s_persist_ok && (s_batch_used <= s_vert_ring.seg_size) &&
                                 (s_noindex || idx_bytes <= s_idx_ring.seg_size);

    if (use_persistent) {
      const size_t stride = s_stride;
      size_t off = s_vert_ring.Alloc(s_batch_used, stride);
      std::memcpy(s_vert_ring.mapped + off, s_batch_bytes.data(), s_batch_used);
      first = (GLint)(off / stride);

      GLuint &vao = s_p_vaos[s_layout & 31];
      if (!vao) {
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, s_vert_ring.vbo);
        uintptr_t o = 0;
        const GLsizei st = (GLsizei)stride;
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, st, (void *)o);
        o += 12;
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (void *)o);
        o += 4;
        if (s_layout & 1) {
          glEnableVertexAttribArray(3);
          glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, st, (void *)o);
          o += 12;
        }
        const int ntc = (int)(s_layout >> 1);
        for (int i = 0; i < ntc && i < 8; ++i) {
          glEnableVertexAttribArray(4 + i);
          glVertexAttribPointer(4 + i, 3, GL_FLOAT, GL_FALSE, st, (void *)o);
          o += 12;
        }
      } else {
        glBindVertexArray(vao);
      }

      if (!s_noindex) {
        // VAO state, but rebound every flush in case other code changed it.
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_idx_ring.vbo);
        idx_off = s_idx_ring.Alloc(idx_bytes, 4);
        std::memcpy(s_idx_ring.mapped + idx_off, s_batch_idx.data(), idx_bytes);
      }

      // Disabled arrays read the generic value (context state).
      static uint32_t generic_layout = ~0u;
      if (generic_layout != s_layout) {
        generic_layout = s_layout;
        if (!(s_layout & 1)) glVertexAttrib3f(3, 0.f, 0.f, 0.f);
        for (int i = (int)(s_layout >> 1); i < 8; ++i) glVertexAttrib3f(4 + i, 0.f, 0.f, 1.f);
      }
    } else {
      constexpr size_t kRing = 8u << 20;
      static GLuint ring = 0;
      static size_t ring_off = 0;
      static GLuint vaos[32] = {};
      if (!ring) {
        glGenBuffers(1, &ring);
        glBindBuffer(GL_ARRAY_BUFFER, ring);
        glBufferData(GL_ARRAY_BUFFER, kRing, nullptr, GL_STREAM_DRAW);
      }
      const size_t stride = s_stride;
      size_t off = (ring_off + stride - 1) / stride * stride;
      glBindBuffer(GL_ARRAY_BUFFER, ring);
      if (off + s_batch_used > kRing) {
        glBufferData(GL_ARRAY_BUFFER, kRing, nullptr, GL_STREAM_DRAW);  // orphan
        off = 0;
      }
      if (s_batch_used <= kRing) {
        if (void *dst = glMapBufferRange(GL_ARRAY_BUFFER, (GLintptr)off, (GLsizeiptr)s_batch_used,
                                         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT |
                                             GL_MAP_INVALIDATE_RANGE_BIT)) {
          std::memcpy(dst, s_batch_bytes.data(), s_batch_used);
          glUnmapBuffer(GL_ARRAY_BUFFER);
          ring_off = off + s_batch_used;
          first = (GLint)(off / stride);
          GLuint &vao = vaos[s_layout & 31];
          if (!vao) {
            glGenVertexArrays(1, &vao);
            glBindVertexArray(vao);
            uintptr_t o = 0;
            const GLsizei st = (GLsizei)stride;
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, st, (void *)o);
            o += 12;
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (void *)o);
            o += 4;
            if (s_layout & 1) {
              glEnableVertexAttribArray(3);
              glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, st, (void *)o);
              o += 12;
            }
            const int ntc = (int)(s_layout >> 1);
            for (int i = 0; i < ntc && i < 8; ++i) {
              glEnableVertexAttribArray(4 + i);
              glVertexAttribPointer(4 + i, 3, GL_FLOAT, GL_FALSE, st, (void *)o);
              o += 12;
            }
          } else {
            glBindVertexArray(vao);
          }
          // Disabled arrays read the generic value (context state).
          static uint32_t generic_layout = ~0u;
          if (generic_layout != s_layout) {
            generic_layout = s_layout;
            if (!(s_layout & 1)) glVertexAttrib3f(3, 0.f, 0.f, 0.f);
            for (int i = (int)(s_layout >> 1); i < 8; ++i) glVertexAttrib3f(4 + i, 0.f, 0.f, 1.f);
          }

          if (!s_noindex) {
            constexpr size_t kIdxRing = 2u << 20;
            static GLuint idx_ring = 0;
            static size_t idx_ring_off = 0;
            if (!idx_ring) {
              glGenBuffers(1, &idx_ring);
              glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, idx_ring);
              glBufferData(GL_ELEMENT_ARRAY_BUFFER, kIdxRing, nullptr, GL_STREAM_DRAW);
            }
            idx_off = (idx_ring_off + 1) / 2 * 2;
            const size_t idx_bytes_old = s_batch_nidx * sizeof(uint16_t);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, idx_ring);
            if (idx_off + idx_bytes_old > kIdxRing) {
              glBufferData(GL_ELEMENT_ARRAY_BUFFER, kIdxRing, nullptr, GL_STREAM_DRAW);  // orphan
              idx_off = 0;
            }
            if (idx_bytes_old <= kIdxRing) {
              if (void *dst_idx = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)idx_off, (GLsizeiptr)idx_bytes_old,
                                                   GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT |
                                                       GL_MAP_INVALIDATE_RANGE_BIT)) {
                std::memcpy(dst_idx, s_batch_idx.data(), idx_bytes_old);
                glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
                idx_ring_off = idx_off + idx_bytes_old;
              } else {
                return;  // map failed: drop batch
              }
            }
          }
        } else {
          return;  // map failed: drop the batch rather than draw garbage
        }
      }
    }
  } else {
    static uint32_t s_vao_layout = ~0u;
    if (!s_vao) {
      glGenVertexArrays(1, &s_vao);
      glGenBuffers(1, &s_vbo);
    }

    glBindVertexArray(s_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glBufferData(GL_ARRAY_BUFFER, s_batch_used, s_batch_bytes.data(), GL_STREAM_DRAW);
    if (s_vao_layout != s_layout) {
      s_vao_layout = s_layout;
      const GLsizei stride = (GLsizei)s_stride;
      uintptr_t off = 0;
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void *)off);
      off += 12;
      glEnableVertexAttribArray(1);
      glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, (void *)off);
      off += 4;
      if (s_layout & 1) {
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, stride, (void *)off);
        off += 12;
      } else {
        glDisableVertexAttribArray(3);
        glVertexAttrib3f(3, 0.f, 0.f, 0.f);
      }
      const int ntc = (int)(s_layout >> 1);
      for (int i = 0; i < 8; ++i) {
        if (i < ntc) {
          glEnableVertexAttribArray(4 + i);
          glVertexAttribPointer(4 + i, 3, GL_FLOAT, GL_FALSE, stride, (void *)off);
          off += 12;
        } else {
          glDisableVertexAttribArray(4 + i);
          glVertexAttrib3f(4 + i, 0.f, 0.f, 1.f);
        }
      }
    }

    if (!s_noindex) {
      static GLuint s_ibo = 0;
      if (!s_ibo) {
        glGenBuffers(1, &s_ibo);
      }
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
      glBufferData(GL_ELEMENT_ARRAY_BUFFER, s_batch_nidx * sizeof(uint16_t), s_batch_idx.data(), GL_STREAM_DRAW);
    }
  }

  static const long s_zdbg_f = [] {
    const char *e = NWII_GETENV("NWII_ZDBG");
    return e ? std::strtol(e, nullptr, 10) : -1L;
  }();
  float zdbg_far = 0.f;
  std::memcpy(&zdbg_far, &g_state.xf[0x1F], 4);
  zdbg_far /= 16777216.0f;
  if (s_zdbg_f >= 0 && g_state.projType == 1 && g_state.zMode.enable &&
      zdbg_far > 0.105f && zdbg_far < 0.115f) {
    static int fn = 0;
    if (fn++ < 80) {
      float lo = 1e30f, hi = -1e30f;
      for (size_t i = 0; i < s_batch_verts; ++i) { const float z = BatchVertexZ(i); lo = std::min(lo, z); hi = std::max(hi, z); }
      printf("[ZFLUSH] verts=%zu view z %g..%g\n", s_batch_verts, lo, hi);
    }
  }
  static const bool s_gxtrace1 = NWII_GETENV("NWII_GXTRACE") != nullptr;
  if (s_gxtrace1) {
    static int dn = 0;
    if (dn++ < 5)
      printf("[GXTRACE] flush #%d verts=%zu\n", dn, s_batch_verts);
  }
  static const bool s_nodraw = NWII_GETENV("NWII_NODRAW") != nullptr;  // perf experiment
  if (!s_nodraw) {
    if (s_noindex) {
      GLC_DRAW_ARRAYS(GL_TRIANGLES, first, (GLsizei)s_batch_verts);
    } else {
      if (!s_oldvbo) {
        ++::nwii::glc::g.draws;
        glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)s_batch_nidx, GL_UNSIGNED_SHORT, (void *)idx_off, first);
      } else {
        ++::nwii::glc::g.draws;
        glDrawElements(GL_TRIANGLES, (GLsizei)s_batch_nidx, GL_UNSIGNED_SHORT, nullptr);
      }
    }
  }
  static const bool s_gxtrace2 = NWII_GETENV("NWII_GXTRACE") != nullptr;
  if (s_gxtrace2) {
    static int en = 0;
    if (en++ < 8) {
      GLint prog = 0, linked = 0;
      glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
      if (prog)
        glGetProgramiv(prog, GL_LINK_STATUS, &linked);
      GLenum err = glGetError();
      printf("[GXTRACE] draw: prog=%d linked=%d glErr=0x%x verts=%zu\n", prog,
             linked, err, s_batch_verts);
      if (prog && !linked) {
        char log[512] = {0};
        GLsizei n = 0;
        glGetProgramInfoLog(prog, 511, &n, log);
        printf("[GXTRACE] link log: %s\n", log);
      }
    }
  }
  if (s_ds_unif_dirty) {
    ++s_ds_unif_draws;
    s_ds_unif_dirty = false;
  }
  s_ds_verts += s_batch_verts;
  s_ds_idx += s_noindex ? s_batch_verts : s_batch_nidx;
  s_batch_used = 0;
  s_batch_verts = 0;
  s_batch_nidx = 0;
}

static void ApplyProjection(GLint uProj) {
  if (uProj < 0)
    return;
  const float *sp = g_state.projection;
  float p[16] = {0};

  if (!g_state.projSet) {
    p[0] = 1;
    p[5] = 1;
    p[10] = 1;
    p[15] = 1;
  } else if (g_state.projType == 0) {
    p[0] = sp[0];
    p[4] = 0;
    p[8] = sp[1];
    p[12] = 0;
    p[1] = 0;
    p[5] = sp[2];
    p[9] = sp[3];
    p[13] = 0;
    p[2] = 0;
    p[6] = 0;
    // Raw GX z; the vertex shader applies the viewport depth range.
    p[10] = sp[4];
    p[14] = sp[5];
    p[3] = 0;
    p[7] = 0;
    p[11] = -1.0f;
    p[15] = 0;
  } else {
    p[0] = sp[0];
    p[4] = 0;
    p[8] = 0;
    p[12] = sp[1];
    p[1] = 0;
    p[5] = sp[2];
    p[9] = 0;
    p[13] = sp[3];
    p[2] = 0;
    p[6] = 0;
    p[10] = sp[4];
    p[14] = sp[5];
    p[3] = 0;
    p[7] = 0;
    p[11] = 0;
    p[15] = 1.0f;
    static const bool zflip = NWII_GETENV("NWII_ORTHO_ZFLIP") != nullptr;
    if (zflip) {
      p[10] = -sp[4];
      p[14] = -sp[5] - 1.0f;
    }
  }
  static const bool s_vtxtrace_p = NWII_GETENV("NWII_VTXTRACE") != nullptr;
  if (s_vtxtrace_p) {
    static int pn = 0;
    if (pn++ < 2)
      printf("[PROJ] type=%u set=%d raw=[%.5f %.2f %.5f %.2f %.2f %.2f]\n",
             g_state.projType, (int)g_state.projSet, sp[0], sp[1], sp[2], sp[3],
             sp[4], sp[5]);
  }
  std::memcpy(s_proj, p, sizeof(s_proj));
  if (UniformChanged(s_active_shader.id, uProj, p, sizeof(p)))
    glUniformMatrix4fv(uProj, 1, GL_FALSE, p);
}

static bool CurrentIsPerspective() {
  static const bool flatz = NWII_GETENV("NWII_FLATZ") != nullptr;
  if (flatz)
    return false;
  return g_state.projSet && g_state.projType == 0;
}

// GX z mode (BP 0x40): compare enable, compare function and depth write.
// NWII_LEGACYZ=1 restores the old rule (depth test only for perspective).
static void ApplyZMode() {
  // NWII_ZNEVER=1 (diagnostic): every fragment fails the depth test, so
  // triangles are still tiled and rasterised but (early-Z) not shaded.
  static const bool s_znever = NWII_GETENV("NWII_ZNEVER") != nullptr;
  if (s_znever) {
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_NEVER);
    glDepthMask(GL_FALSE);
    return;
  }
  static const bool legacy = NWII_GETENV("NWII_LEGACYZ") != nullptr;
  if (legacy) {
    if (CurrentIsPerspective()) {
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LEQUAL);
    } else {
      glDisable(GL_DEPTH_TEST);
    }
    return;
  }
  const auto &z = g_state.zMode;
  if (!z.enable && !z.update) {
    glDisable(GL_DEPTH_TEST);
    return;
  }
  static const GLenum funcs[8] = {GL_NEVER,    GL_LESS,   GL_EQUAL,  GL_LEQUAL,
                                  GL_GREATER,  GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
  // GL only writes depth while the test is on, so a write-only mode tests
  // with ALWAYS.
  glEnable(GL_DEPTH_TEST);
  glDepthFunc(z.enable ? funcs[z.func & 7] : GL_ALWAYS);
  glDepthMask(z.update ? GL_TRUE : GL_FALSE);
}

// Apply the GX blend state (BP 0x41 = PE_CMODE0). Without it every draw is
// opaque, so alpha fades (the WARNING "press" blink), transparent UI and the
// dialogue window never composite. The src/dst factor tables follow the
// documented GX->GL factor order (src uses DST_COLOR at index 2/3, dst uses
// SRC_COLOR).
static void ApplyBlend() {
  uint32_t cm = g_state.bp[0x41];
  bool enable = cm & 1;
  bool subtract = (cm >> 11) & 1;
  int dstF = (cm >> 5) & 7;
  int srcF = (cm >> 8) & 7;
  // Colour (bit 3) and alpha (bit 4) update: alpha-only passes (shadow and
  // effect masks, often with subtractive blending) must leave the colour
  // alone, or they paint the scene black.
  // Alpha exists only in the RGBA6 pixel format (BP 0x43); in the others
  // the EFB keeps whatever alpha it had (Dolphin does the same).
  const bool has_alpha = (g_state.bp[0x43] & 7) == 1;
  const GLboolean cu = (cm >> 3) & 1 ? GL_TRUE : GL_FALSE;
  const GLboolean au = ((cm >> 4) & 1) && has_alpha ? GL_TRUE : GL_FALSE;
  glColorMask(cu, cu, cu, au);
  if (!enable && ((cm >> 1) & 1)) {
    // Logic op (bits 12-15), approximated with blending as Dolphin does
    // where the API has no logic ops: MKWii's depth pass ORs zero, which must
    // leave the scene untouched instead of painting it black.
    struct Approx { GLenum s, d; bool sub; };
    static const Approx ops[16] = {
        {GL_ZERO, GL_ZERO, false},                     // CLEAR
        {GL_DST_COLOR, GL_ZERO, false},                // AND
        {GL_ONE, GL_ZERO, false},                      // AND_REVERSE (approx)
        {GL_ONE, GL_ZERO, false},                      // COPY
        {GL_ZERO, GL_ONE_MINUS_SRC_COLOR, false},      // AND_INVERTED
        {GL_ZERO, GL_ONE, false},                      // NOOP
        {GL_ONE_MINUS_DST_COLOR, GL_ONE_MINUS_SRC_COLOR, false}, // XOR
        {GL_ONE, GL_ONE_MINUS_SRC_COLOR, false},       // OR
        {GL_ONE_MINUS_DST_COLOR, GL_ZERO, false},      // NOR (approx)
        {GL_ONE_MINUS_DST_COLOR, GL_ZERO, false},      // EQUIV (approx)
        {GL_ONE_MINUS_DST_COLOR, GL_ZERO, false},      // INVERT
        {GL_ONE, GL_ONE_MINUS_DST_COLOR, false},       // OR_REVERSE
        {GL_ONE_MINUS_SRC_COLOR, GL_ZERO, false},      // COPY_INVERTED
        {GL_ONE_MINUS_SRC_COLOR, GL_ONE, false},       // OR_INVERTED
        {GL_ONE_MINUS_DST_COLOR, GL_ONE, false},       // NAND (approx)
        {GL_ONE, GL_ONE, false},                       // SET (approx)
    };
    const Approx &a = ops[(cm >> 12) & 0xF];
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(a.s, a.d);
    return;
  }
  if (!enable) { glDisable(GL_BLEND); return; }
  static const GLenum srcMap[8] = {
      GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR,
      GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
  static const GLenum dstMap[8] = {
      GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
      GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
  glEnable(GL_BLEND);
  if (subtract) {
    glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
    glBlendFunc(GL_ONE, GL_ONE);
  } else {
    glBlendEquation(GL_FUNC_ADD);
    GLenum s = srcMap[srcF], d = dstMap[dstF];
    if (!has_alpha) {
      // Without an alpha channel the destination alpha reads as one.
      auto fix = [](GLenum f) {
        return f == GL_DST_ALPHA ? GL_ONE : f == GL_ONE_MINUS_DST_ALPHA ? GL_ZERO : f;
      };
      s = fix(s);
      d = fix(d);
    }
    glBlendFunc(s, d);
  }
}

// Backface culling from BP 0x00 (GEN_MODE), bits 14-15: 0 none, 1 cull back,
// 2 cull front, 3 cull all.
//
// The subtlety is which way round GL is told about it. Our projection negates
// Y, so a triangle that is counter-clockwise on the console arrives clockwise
// here. Rather than fight that per draw, front-facing is declared clockwise and
// the cull target left at GL's default back face; culling the front is then a
// matter of declaring counter-clockwise instead. Switching glCullFace while
// leaving the default GL_CCW winding removes the opposite half of the scene --
// that is what took out foliage and text on the first attempt.
//
// NWII_NOCULL=1 disables culling entirely.
// The EFB is 640x528 (480 visible lines plus scratch) with GX's origin at the top left; the GL framebuffer
// keeps OpenGL's bottom-left origin, so every rectangle flips vertically.
// (kEfbWidth/kEfbHeight and the EFB scale are defined near the top.)

// GX viewport (XF 0x101A-0x101F): scale and offset per axis, offsets biased
// by 342. Without it every draw covered the whole EFB, which broke anything
// rendered into part of the screen (Mii faces, previews, render-to-texture).
static void ApplyViewport() {
  float v[6];
  for (int i = 0; i < 6; ++i)
    std::memcpy(&v[i], &g_state.xf[0x1A + i], 4);
  const float width = 2.0f * v[0], height = -2.0f * v[1];
  const int S = nwii_efb_scale();
  if (!(width > 0.0f) || !(height > 0.0f) || width > 4096.0f || height > 4096.0f) {
    glViewport(0, 0, ScaledEfbWidth(), ScaledEfbHeight());
    return;
  }
  // As on the console (and Dolphin), the BP 0x59 scissor offset shifts the
  // screen coordinates of vertices too, not only the scissor rectangle. The
  // 342 bias was hard-coded here, which only holds when the offset is 171.
  // NWII_NOVPOFF=1 restores the old behaviour (diagnostic).
  const uint32_t off = g_state.bp[0x59];
  static const bool s_env_novpoff = NWII_GETENV("NWII_NOVPOFF") != nullptr;
  const bool s_novpoff = s_env_novpoff || (off & 0xFFFFF) == 0;
  const float off_x = s_novpoff ? 342.0f : (float)((off & 0x3FF) * 2);
  const float off_y = s_novpoff ? 342.0f : (float)(((off >> 10) & 0x3FF) * 2);
  const float left = v[3] - off_x - v[0];
  const float top = v[4] - off_y + v[1];
  glViewport((GLint)std::lround(left * S),
             (GLint)std::lround((kEfbHeight - (top + height)) * S),
             (GLsizei)std::lround(width * S), (GLsizei)std::lround(height * S));
}

// GX scissor (BP 0x20/0x21, inclusive corners biased by 342, BP 0x59 offset).
static void ApplyScissor() {
  // NWII_TINYSCISSOR=1 (diagnostic): draws clip to one pixel, so the CPU and
  // driver work stays and almost all GPU fragment work goes.
  static const bool s_tiny = NWII_GETENV("NWII_TINYSCISSOR") != nullptr;
  if (s_tiny) {
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, 1, 1);
    return;
  }
  const uint32_t tl = g_state.bp[0x20], br = g_state.bp[0x21];
  if (!tl && !br) {
    glDisable(GL_SCISSOR_TEST);
    return;
  }
  const uint32_t off = g_state.bp[0x59];
  const int off_x = (int)(off & 0x3FF) * 2 - 342;
  const int off_y = (int)((off >> 10) & 0x3FF) * 2 - 342;
  const int x0 = (int)((tl >> 12) & 0xFFF) - 342 - off_x;
  const int y0 = (int)(tl & 0xFFF) - 342 - off_y;
  const int x1 = (int)((br >> 12) & 0xFFF) - 342 - off_x;
  const int y1 = (int)(br & 0xFFF) - 342 - off_y;
  if (x1 < x0 || y1 < y0) {
    glDisable(GL_SCISSOR_TEST);
    return;
  }
  const int S = nwii_efb_scale();
  glEnable(GL_SCISSOR_TEST);
  glScissor(x0 * S, (kEfbHeight - (y1 + 1)) * S, (x1 - x0 + 1) * S, (y1 - y0 + 1) * S);
}

static void ApplyCullMode() {
  static const bool no_cull = NWII_GETENV("NWII_NOCULL") != nullptr;
  const uint8_t m = g_state.cullMode;
  if (no_cull || m == 0) {
    glDisable(GL_CULL_FACE);
    return;
  }
  glEnable(GL_CULL_FACE);
  glCullFace(m == 3 ? GL_FRONT_AND_BACK : GL_BACK);
  glFrontFace(m == 2 ? GL_CCW : GL_CW);
}

// XF texture coordinate generation (XF 0x1040 TexMtxInfo, 0x1050 PostMtxInfo),
// as the hardware does it: pick a source row (position, normal, colour or one
// of the eight texture coordinates), transform it by the vertex's texture
// matrix (2x4 for ST, 3x4 for STQ), then optionally normalise and apply the
// dual-texgen post matrix. Character eyes, environment-mapped trophies,
// scrolling backgrounds and the menus' masked videos all depend on it.
static const float kIdentity3x4[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};

// Rows (4 floats) of the position/texture and post matrix banks that XF
// writes have touched; set where the renderer applies those writes.
static uint64_t s_pos_rows_loaded = 0, s_post_rows_loaded = 0;

static const float *TexMatrix(const float *bank, int idx, int rows) {
  if (idx < 0 || idx * 4 + rows * 4 > 256)
    return kIdentity3x4;
  // A slot never loaded reads as zeros (GXInit loads GX_IDENTITY and
  // GX_PTIDENTITY, possibly before we tracked XF writes): use identity.
  // Checked with the loaded-rows mask instead of scanning the 8-12 floats,
  // which ran per vertex and per texgen.
  const uint64_t loaded =
      bank == g_state.postMatrices ? s_post_rows_loaded : s_pos_rows_loaded;
  const uint64_t want = ((rows >= 64 ? ~0ull : ((1ull << rows) - 1)) << idx);
  return (loaded & want) ? &bank[idx * 4] : kIdentity3x4;
}

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

struct PackCtx;

// Texgen/vertex packing specialised per texgen kind, matrices resolved per
// index change, NEON 3x4 transforms. Written with Gemini.
// The texgen registers decoded once per primitive (XF state cannot change
// inside one), with the post matrix resolved and the texture matrix cached
// by index: GenerateTexCoords ran per vertex and was 16% of the render
// thread in a race, most of it re-decoding the same registers. Each texgen
// is classified into a Kind so the per-vertex loop does one switch.
struct TexGenPlan {
  int count = 0;
  bool dual = false;
  struct Gen {
    enum Kind : uint8_t {
      REG_POS,
      REG_NORM,
      REG_COLOR,
      REG_TEX,
      REG_CONST,
      EMBOSS,
      COLOR_GEN,
    } kind;
    uint8_t tex_idx, from;
    bool stq, abc1, from_texcoord, normalize;
    const float *post;
    int last_idx;
    const float *m;
    bool is_identity;
    void (*fn)(PackCtx &c, int i, Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]);
  } g[8];
};

struct PackCtx {
  const uint32_t *xf = nullptr;
  const float *pos = nullptr;
  const float *nrm = nullptr;
  const float *post = nullptr;
  int numTexGens = 0;
  uint64_t pos_rows = 0;
  uint64_t post_rows = 0;
  TexGenPlan tg;
  uint32_t layout = 0;
  uint32_t stride = 16;
};

static PackCtx s_rc;

static PackCtx& RenderCtx() {
  s_rc.xf = g_state.xf;
  s_rc.pos = g_state.posMatrices;
  s_rc.nrm = g_state.normalMatrices;
  s_rc.post = g_state.postMatrices;
  s_rc.numTexGens = g_state.numTexGens;
  s_rc.pos_rows = s_pos_rows_loaded;
  s_rc.post_rows = s_post_rows_loaded;
  s_rc.layout = s_layout;
  s_rc.stride = s_stride;
  return s_rc;
}

static const float *TexMatrix(PackCtx &c, const float *bank, int idx, int rows) {
  if (idx < 0 || idx * 4 + rows * 4 > 256)
    return kIdentity3x4;
  const uint64_t loaded = (bank == c.post) ? c.post_rows : c.pos_rows;
  const uint64_t want = ((rows >= 64 ? ~0ull : ((1ull << rows) - 1)) << idx);
  return (loaded & want) ? &bank[idx * 4] : kIdentity3x4;
}

static inline void ResolveTexMatrix(PackCtx &c, TexGenPlan::Gen &g, int idx) {
  if (__builtin_expect(idx != g.last_idx, 0)) {
    g.last_idx = idx;
    g.m = (g.from_texcoord && idx < 30) ? kIdentity3x4
                                        : TexMatrix(c, c.pos, idx, g.stq ? 3 : 2);
    g.is_identity = (g.m == kIdentity3x4);
  }
}

static inline void ApplyPostDual(PackCtx &c, TexGenPlan::Gen &g, float out[3]) {
  if (c.tg.dual) {
    if (g.normalize) {
      const float len = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
      if (len > 0.0f) {
        out[0] /= len; out[1] /= len; out[2] /= len;
      }
    }
    const float *pm = g.post;
    if (pm) {
      const float s = out[0], t = out[1], q = out[2];
      out[0] = pm[0] * s + pm[1] * t + pm[2] * q + pm[3];
      out[1] = pm[4] * s + pm[5] * t + pm[6] * q + pm[7];
      out[2] = pm[8] * s + pm[9] * t + pm[10] * q + pm[11];
    }
  }
}

static inline void TransformTexCoord(PackCtx &c, TexGenPlan::Gen &g, const float c_in[4], float out[3]) {
  if (g.is_identity) {
    out[0] = c_in[0];
    out[1] = c_in[1];
    out[2] = g.stq ? c_in[2] : 1.0f;
  } else {
    const float *m = g.m;
#if defined(__aarch64__)
    float32x4_t vc = vld1q_f32(c_in);
    float32x4_t r0 = vld1q_f32(m);
    float32x4_t r1 = vld1q_f32(m + 4);
    out[0] = vaddvq_f32(vmulq_f32(r0, vc));
    out[1] = vaddvq_f32(vmulq_f32(r1, vc));
    if (g.stq) {
      float32x4_t r2 = vld1q_f32(m + 8);
      out[2] = vaddvq_f32(vmulq_f32(r2, vc));
    } else {
      out[2] = 1.0f;
    }
#else
    out[0] = m[0] * c_in[0] + m[1] * c_in[1] + m[2] * c_in[2] + m[3] * c_in[3];
    out[1] = m[4] * c_in[0] + m[5] * c_in[1] + m[6] * c_in[2] + m[7] * c_in[3];
    out[2] = g.stq ? m[8] * c_in[0] + m[9] * c_in[1] + m[10] * c_in[2] + m[11] * c_in[3] : 1.0f;
#endif
  }
}

static void TexGen_REG_POS(PackCtx &c, int i, TexGenPlan::Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]) {
  float coord[4] = {vtx.raw_pos[0], vtx.raw_pos[1], vtx.raw_pos[2], 1.0f};
  if (!g.abc1) coord[2] = 1.0f;
  ResolveTexMatrix(c, g, vtx.texMtxIdx[i]);
  TransformTexCoord(c, g, coord, out);
  ApplyPostDual(c, g, out);
}

static void TexGen_REG_NORM(PackCtx &c, int i, TexGenPlan::Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]) {
  float coord[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  if (vtx.has_norm) {
    coord[0] = vtx.raw_norm[0]; coord[1] = vtx.raw_norm[1]; coord[2] = vtx.raw_norm[2];
  }
  if (!g.abc1) coord[2] = 1.0f;
  ResolveTexMatrix(c, g, vtx.texMtxIdx[i]);
  TransformTexCoord(c, g, coord, out);
  ApplyPostDual(c, g, out);
}

static void TexGen_REG_COLOR(PackCtx &c, int i, TexGenPlan::Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]) {
  float coord[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  if (vtx.has_color) {
    coord[0] = vtx.color[0]; coord[1] = vtx.color[1]; coord[2] = vtx.color[2];
  }
  if (!g.abc1) coord[2] = 1.0f;
  ResolveTexMatrix(c, g, vtx.texMtxIdx[i]);
  TransformTexCoord(c, g, coord, out);
  ApplyPostDual(c, g, out);
}

static void TexGen_REG_TEX(PackCtx &c, int i, TexGenPlan::Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]) {
  float coord[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  if (vtx.has_tex[g.tex_idx]) {
    coord[0] = vtx.tex[g.tex_idx][0];
    coord[1] = vtx.tex[g.tex_idx][1];
  }
  if (!g.abc1) coord[2] = 1.0f;
  ResolveTexMatrix(c, g, vtx.texMtxIdx[i]);
  TransformTexCoord(c, g, coord, out);
  ApplyPostDual(c, g, out);
}

static void TexGen_REG_CONST(PackCtx &c, int i, TexGenPlan::Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]) {
  float coord[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  if (!g.abc1) coord[2] = 1.0f;
  ResolveTexMatrix(c, g, vtx.texMtxIdx[i]);
  TransformTexCoord(c, g, coord, out);
  ApplyPostDual(c, g, out);
}

static void TexGen_EMBOSS(PackCtx &c, int i, TexGenPlan::Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]) {
  if ((int)g.from < i) {
    out[0] = prev[g.from][0]; out[1] = prev[g.from][1]; out[2] = prev[g.from][2];
  } else {
    out[0] = 0.0f; out[1] = 0.0f; out[2] = 1.0f;
  }
  ApplyPostDual(c, g, out);
}

static void TexGen_COLOR_GEN(PackCtx &c, int i, TexGenPlan::Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]) {
  if (vtx.has_color) {
    out[0] = vtx.color[0];
    out[1] = vtx.color[1];
  } else {
    out[0] = 1.0f;
    out[1] = 1.0f;
  }
  out[2] = 1.0f;
  ApplyPostDual(c, g, out);
}

typedef void (*TexGenFn)(PackCtx &c, int i, TexGenPlan::Gen &g, const VertexData &vtx, const float (*prev)[3], float out[3]);
static const TexGenFn s_texgen_fntable[7] = {
  TexGen_REG_POS,
  TexGen_REG_NORM,
  TexGen_REG_COLOR,
  TexGen_REG_TEX,
  TexGen_REG_CONST,
  TexGen_EMBOSS,
  TexGen_COLOR_GEN
};

static void PrepareTexGen(PackCtx &c) {
  c.tg.count = c.numTexGens > 8 ? 8 : c.numTexGens;
  c.tg.dual = (c.xf[0x012] & 1) != 0;
  for (int i = 0; i < c.tg.count; ++i) {
    auto &g = c.tg.g[i];
    const uint32_t info = c.xf[0x040 + i];
    g.stq = (info >> 1) & 1;
    g.abc1 = (info >> 2) & 1;
    const uint32_t type = (info >> 4) & 7;
    const uint32_t src = (info >> 7) & 0x1F;
    g.from = (uint8_t)((info >> 12) & 7);
    g.from_texcoord = src >= 5 && src <= 12;
    g.tex_idx = g.from_texcoord ? (uint8_t)(src - 5) : 0;
    if (type == 0)
      g.kind = src == 0                           ? TexGenPlan::Gen::REG_POS
               : (src == 1 || src == 3 || src == 4) ? TexGenPlan::Gen::REG_NORM
               : src == 2                           ? TexGenPlan::Gen::REG_COLOR
               : g.from_texcoord                    ? TexGenPlan::Gen::REG_TEX
                                                    : TexGenPlan::Gen::REG_CONST;
    else
      g.kind = type == 1 ? TexGenPlan::Gen::EMBOSS : TexGenPlan::Gen::COLOR_GEN;
    const uint32_t post = c.xf[0x050 + i];
    g.normalize = ((post >> 8) & 1) != 0;
    g.post = c.tg.dual ? TexMatrix(c, c.post, (int)(post & 0x3F), 3) : nullptr;
    g.last_idx = -1;
    g.m = kIdentity3x4;
    g.is_identity = true;
    g.fn = s_texgen_fntable[(int)g.kind];
  }
}

static inline void TexGenOne(PackCtx &c, int i, const VertexData &vtx, const float (*prev)[3], float out[3]) {
  c.tg.g[i].fn(c, i, c.tg.g[i], vtx, prev, out);
}

static void TexGenLog(PackCtx &c, const VertexData &vtx, const float (*tc)[3]) {
  const int count = c.tg.count;
  const bool dual = c.tg.dual;
  static std::vector<uint64_t> seen;
  uint64_t key = (uint64_t)count | ((uint64_t)c.xf[0x040] << 4) |
                 ((uint64_t)vtx.texMtxIdx[0] << 40) | ((uint64_t)dual << 50) |
                 ((uint64_t)(c.xf[0x041] & 0xFFF) << 51);
  if (seen.size() < 80 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
    seen.push_back(key);
    const float t1[3] = {count > 1 ? tc[1][0] : 0.0f, count > 1 ? tc[1][1] : 0.0f,
                         count > 1 ? tc[1][2] : 1.0f};
    printf("[TEXGEN] n=%d dual=%d info=%08X,%08X post=%08X idx=%u,%u in0=(%.3f,%.3f)%s pos=(%.1f,%.1f,%.1f) out0=(%.3f,%.3f,%.3f) out1=(%.3f,%.3f,%.3f)\n",
           count, dual ? 1 : 0, c.xf[0x040], c.xf[0x041], c.xf[0x050],
           vtx.texMtxIdx[0], vtx.texMtxIdx[1], vtx.tex[0][0], vtx.tex[0][1],
           vtx.has_tex[0] ? "" : "(none)", vtx.raw_pos[0], vtx.raw_pos[1], vtx.raw_pos[2],
           tc[0][0], tc[0][1], tc[0][2], t1[0], t1[1], t1[2]);
    const float *m = TexMatrix(c, c.pos, vtx.texMtxIdx[0], 3);
    printf("          mtx0=[%.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f]\n",
           m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11]);
    fflush(stdout);
  }
}
static const bool s_tglog = NWII_GETENV("NWII_TEXGENLOG") != nullptr;

static void GenerateTexCoords(const VertexData &vtx, BatchVertex &bv) {
  for (int i = 0; i < 8; ++i) {
    bv.tc[i][0] = bv.tc[i][1] = 0.0f;
    bv.tc[i][2] = 1.0f;
  }
  PackCtx &c = RenderCtx();
  PrepareTexGen(c);
  for (int i = 0; i < c.tg.count; ++i)
    TexGenOne(c, i, vtx, bv.tc, bv.tc[i]);
  if (s_tglog && c.tg.count > 0)
    TexGenLog(c, vtx, bv.tc);
}

static void BuildVertex(PackCtx &c, const VertexData &vtx, uint8_t *p) {
  float xyz[3] = {vtx.pos[0], vtx.pos[1], vtx.pos[2]};
  const int mtx_base = vtx.posMtxIdx * 4;
  if (!vtx.pre_xf && vtx.has_pos && mtx_base + 12 <= 256) {
    const float *mm = c.pos + mtx_base;
#if defined(__aarch64__)
    float32x4_t p4 = {xyz[0], xyz[1], xyz[2], 1.0f};
    float32x4_t m0 = vld1q_f32(mm);
    float32x4_t m1 = vld1q_f32(mm + 4);
    float32x4_t m2 = vld1q_f32(mm + 8);
    xyz[0] = vaddvq_f32(vmulq_f32(m0, p4));
    xyz[1] = vaddvq_f32(vmulq_f32(m1, p4));
    xyz[2] = vaddvq_f32(vmulq_f32(m2, p4));
#else
    const float x = xyz[0], y = xyz[1], z = xyz[2];
    xyz[0] = x * mm[0] + y * mm[1] + z * mm[2] + mm[3];
    xyz[1] = x * mm[4] + y * mm[5] + z * mm[6] + mm[7];
    xyz[2] = x * mm[8] + y * mm[9] + z * mm[10] + mm[11];
#endif
  }
  static const bool s_ortho_flatz = NWII_GETENV("NWII_ORTHO_FLATZ") != nullptr;
  if (s_ortho_flatz && !CurrentIsPerspective())
    xyz[2] = 0.0f;
  std::memcpy(p, xyz, 12);

  if (vtx.has_color) {
#if defined(__aarch64__)
    float32x4_t v = vld1q_f32(vtx.color);
    v = vmaxq_f32(v, vdupq_n_f32(0.0f));
    v = vminq_f32(v, vdupq_n_f32(1.0f));
    v = vmlaq_n_f32(vdupq_n_f32(0.5f), v, 255.0f);
    uint32x4_t u32 = vcvtq_u32_f32(v);
    uint16x4_t u16 = vmovn_u32(u32);
    uint8x8_t u8 = vmovn_u16(vcombine_u16(u16, u16));
    std::memcpy(p + 12, &u8, 4);
#else
    const auto u8_fn = [](float f) -> uint8_t {
      f = f < 0.f ? 0.f : (f > 1.f ? 1.f : f);
      return (uint8_t)(f * 255.f + 0.5f);
    };
    p[12] = u8_fn(vtx.color[0]); p[13] = u8_fn(vtx.color[1]);
    p[14] = u8_fn(vtx.color[2]); p[15] = u8_fn(vtx.color[3]);
#endif
  } else {
    static const uint32_t kWhite = 0xFFFFFFFF;
    std::memcpy(p + 12, &kWhite, 4);
  }
  p += 16;

  if (c.layout & 1) {
    float n[3] = {0.0f, 0.0f, 0.0f};
    if (vtx.has_norm) {
      const int nb = 3 * (vtx.posMtxIdx & 31);
      if (!vtx.pre_xf && nb + 9 <= 96) {
        const float *nm = c.nrm + nb;
#if defined(__aarch64__)
        float32x4_t n3 = {vtx.norm[0], vtx.norm[1], vtx.norm[2], 0.0f};
        float32x4_t r0 = {nm[0], nm[1], nm[2], 0.0f};
        float32x4_t r1 = {nm[3], nm[4], nm[5], 0.0f};
        float32x4_t r2 = {nm[6], nm[7], nm[8], 0.0f};
        n[0] = vaddvq_f32(vmulq_f32(r0, n3));
        n[1] = vaddvq_f32(vmulq_f32(r1, n3));
        n[2] = vaddvq_f32(vmulq_f32(r2, n3));
#else
        n[0] = vtx.norm[0] * nm[0] + vtx.norm[1] * nm[1] + vtx.norm[2] * nm[2];
        n[1] = vtx.norm[0] * nm[3] + vtx.norm[1] * nm[4] + vtx.norm[2] * nm[5];
        n[2] = vtx.norm[0] * nm[6] + vtx.norm[1] * nm[7] + vtx.norm[2] * nm[8];
#endif
      } else {
        n[0] = vtx.norm[0]; n[1] = vtx.norm[1]; n[2] = vtx.norm[2];
      }
    }
    std::memcpy(p, n, 12);
    p += 12;
  }

  float (*tc)[3] = reinterpret_cast<float (*)[3]>(p);
  const int count = c.tg.count;
  for (int i = 0; i < count; ++i) {
    TexGenOne(c, i, vtx, tc, tc[i]);
  }
  const int num_tex = (int)(c.layout >> 1);
  for (int i = count; i < num_tex; ++i) {
    tc[i][0] = 0.0f; tc[i][1] = 0.0f; tc[i][2] = 1.0f;
  }
  if (s_tglog && count > 0)
    TexGenLog(c, vtx, tc);

  static const bool s_vtxtrace_v = NWII_GETENV("NWII_VTXTRACE") != nullptr;
  if (s_vtxtrace_v) {
    static int vn = 0;
    if (vn++ < 14)
      printf("[VTX] raw=(%.1f,%.1f,%.1f) view=(%.1f,%.1f,%.1f) uv=(%.3f,%.3f) "
             "tex0=%ux%u fmt=%u\n",
             vtx.pos[0], vtx.pos[1], vtx.pos[2], xyz[0], xyz[1], xyz[2],
             count > 0 ? tc[0][0] : 0.0f, count > 0 ? tc[0][1] : 0.0f,
             g_state.texStages[0].width, g_state.texStages[0].height,
             g_state.texStages[0].format);
  }
}

// Room for `verts` more packed vertices at the end of the batch.
static uint8_t *BatchReserve(size_t verts) {
  const size_t need = s_batch_used + verts * s_stride;
  if (need > s_batch_bytes.size())
    s_batch_bytes.resize(std::max<size_t>(need, std::max<size_t>(s_batch_bytes.size() * 2, 1u << 20)));
  return s_batch_bytes.data() + s_batch_used;
}

static void BatchCommit(size_t verts) {
  s_batch_used += verts * s_stride;
  s_batch_verts += verts;
}

static bool s_batch_open = false;
static uint8_t s_batch_prim = 0;

static int s_compiles_this_frame = 0;
static const int kMaxCompilesPerFrame = 12;
static const bool s_shader_budget_enabled = NWII_GETENV("NWII_SHADERBUDGET") != nullptr;
// NWII_COPYLOG: log EFB-to-texture copies with the draws that preceded them.
static const bool s_copylog_draws = NWII_GETENV("NWII_COPYLOG") != nullptr;
static std::vector<std::string> s_copylog_lines;
static bool InDumpFrames(long first);
// Source rect of the last display (XFB) copy, for screen-space PIXWATCH points.
static int s_dump_id = 0;  // on-demand dump number (files/dumpnow)
static bool s_dump_request = false;  // set by NWII_AUTODUMP (dark XFB frame)
static uint64_t s_last_split_copy = 0;  // frame of the last 608x228 copy (2P race)
static int s_disp_sx = 16, s_disp_sy = 0, s_disp_sw = 608, s_disp_sh = 456;
// NWII_DUMPFACE: full DUMP of the draws before the first 192x192 EFB copy.
static const bool s_dump_until_face = NWII_GETENV("NWII_DUMPFACE") != nullptr;
static bool s_face_copied = false;
// Set by SetupDrawState when the draw's shader isn't ready: DrawPrimitive then
// skips emitting its vertices instead of drawing them with the wrong shader.
static bool s_skip_draw = false;

static void SetupDrawState(const GXCommand &cmd);
static void EmitPrimitive(const GXCommand &cmd);

static void DrawPrimitive(const GXCommand &cmd) {
  const auto &v = cmd.vertices;
  const size_t n = v.size();
  if (n == 0)
    return;

  static const bool s_drawlog = NWII_GETENV("NWII_DRAWLOG") != nullptr;
  if (s_drawlog) {
    static int dn = 0;
    if (dn < 40) {

      printf("[DRAW %02d] prim=0x%02X verts=%zu hash=%llx tex0=%dx%d fmt=%d "
             "map=%d "
             "| bp00=%06X F3=%06X C0=%06X C1=%06X C2=%06X C3=%06X 28=%06X "
             "cp50=%08X\n",
             dn, cmd.prim_type, n,
             (unsigned long long)g_state.GetShaderHash(cmd.prim_type),
             g_state.texStages[0].width, g_state.texStages[0].height,
             g_state.texStages[0].format, (int)g_state.tevStages[0].texMap,
             g_state.bp[0x00], g_state.bp[0xF3], g_state.bp[0xC0],
             g_state.bp[0xC1], g_state.bp[0xC2], g_state.bp[0xC3],
             g_state.bp[0x28], g_state.cp[0x50]);

      uint32_t th = 2166136261u, nz = 0;
      uint32_t off = g_state.texStages[0].tlut_offset;
      for (uint32_t i = 0; i < 512 && off + i < sizeof(g_state.tlutMem); ++i) {
        uint8_t b = g_state.tlutMem[off + i];
        th = (th ^ b) * 16777619u;
        if (b)
          ++nz;
      }

      uint32_t dh = 2166136261u, dnz = 0;
      uint32_t base = g_state.texStages[0].base_addr;
      if (g_ctx_ptr) {
        for (uint32_t i = 0; i < 2048; ++i) {
          uint8_t b = g_ctx_ptr->mmu.read8(base + i);
          dh = (dh ^ b) * 16777619u;
          if (b)
            ++dnz;
        }
      }
      printf("          tlut off=%u hash=%08X nonzero=%u/512 src=%08X | "
             "texdata base=%08X hash=%08X nonzero=%u/2048\n",
             off, th, nz, g_state.tlutSrcAddr, base, dh, dnz);
      ++dn;
    }
  }

  if (!s_batch_open || s_batch_prim != (uint8_t)cmd.prim_type) {
    FlushBatch();
    SetupDrawState(cmd);
    s_batch_open = true;
    s_batch_prim = (uint8_t)cmd.prim_type;
  }
  // NWII_DUMPFRAME=<n>: describe every draw of frame n (stages, textures,
  // blend, alpha test, depth) to find what a screen fails to show.
  static const long s_dump_frame = [] {
    const char *e = NWII_GETENV("NWII_DUMPFRAME");
    return e ? std::strtol(e, nullptr, 10) : -1L;
  }();
  // NWII_DUMPYUV: the first draws that sample three I8 textures (THP video
  // planes converted to RGB by TEV).
  static const bool s_dump_yuv = NWII_GETENV("NWII_DUMPYUV") != nullptr;
  static int s_yuv_dumps = 0;
  bool yuv_draw = false;
  if (s_dump_yuv && s_yuv_dumps < 400) {
    int i8 = 0;
    for (int s = 0; s < g_state.numTevStages && s < 16; ++s)
      if (g_state.texStages[g_state.tevStages[s].texMap & 7].format == 1) ++i8;
    if (i8 >= 3 && g_state.texStages[0].width >= 256) {
      yuv_draw = true;
      ++s_yuv_dumps;
    }
  }
  if (InDumpFrames(s_dump_frame) || yuv_draw ||
      (s_dump_until_face && !s_face_copied && g_state.numTevStages == 4 && g_state.numTexGens == 2)) {
    static int index = 0;
    printf("[DUMP %03d] prim=0x%02X verts=%zu skip=%d stages=%d texgens=%d chans=%d "
           "blend=%06X alpha=%06X z=%06X cull=%d\n",
           index++, cmd.prim_type, n, s_skip_draw ? 1 : 0, g_state.numTevStages,
           g_state.numTexGens, g_state.numChans, g_state.bp[0x41],
           g_state.bp[0xF3], g_state.bp[0x40], g_state.cullMode);
    printf("    color RA/BG=%06X/%06X %06X/%06X %06X/%06X %06X/%06X konst=%06X/%06X %06X/%06X ksel=%06X swap=%06X\n",
           g_state.tevColorRA[0], g_state.tevColorBG[0], g_state.tevColorRA[1],
           g_state.tevColorBG[1], g_state.tevColorRA[2], g_state.tevColorBG[2],
           g_state.tevColorRA[3], g_state.tevColorBG[3], g_state.tevKonstRA[0],
           g_state.tevKonstBG[0], g_state.tevKonstRA[1], g_state.tevKonstBG[1],
           g_state.bp[0xF6], g_state.bp[0xC1]);
    {
      float vp[6];
      for (int i = 0; i < 6; ++i)
        std::memcpy(&vp[i], &g_state.xf[0x1A + i], 4);
      const float *sp = g_state.projection;
      printf("    proj type=%u set=%d [%.5f %.3f %.5f %.3f %.6f %.4f] vp=[%.1f %.1f %.1f %.1f %.1f %.1f] scis=%06X/%06X\n",
             g_state.projType, (int)g_state.projSet, sp[0], sp[1], sp[2], sp[3], sp[4], sp[5],
             vp[0], vp[1], vp[2], vp[3], vp[4], vp[5], g_state.bp[0x20], g_state.bp[0x21]);
      uint32_t lc[8];
      for (int i = 0; i < 8; ++i)
        std::memcpy(&lc[i], &g_state.lights[i][3], 4);
      printf("    chan ctrl=%X,%X,%X,%X mat=%08X,%08X amb=%08X,%08X nchan=%X light=%08X %08X %08X %08X "
             "l0pos=(%.1f,%.1f,%.1f) l0dir=(%.2f,%.2f,%.2f)\n",
             g_state.xf[0x0E], g_state.xf[0x0F], g_state.xf[0x10], g_state.xf[0x11],
             g_state.xf[0x0C], g_state.xf[0x0D], g_state.xf[0x0A], g_state.xf[0x0B],
             g_state.xf[0x09], lc[0], lc[1], lc[2], lc[3], g_state.lights[0][10],
             g_state.lights[0][11], g_state.lights[0][12], g_state.lights[0][13],
             g_state.lights[0][14], g_state.lights[0][15]);
      printf("    tev0 C0=%06X C1=%06X tref=%06X\n", g_state.bp[0xC0], g_state.bp[0xC1],
             g_state.bp[0x28]);
      {
        GLint cur = 0, cc0 = -999;
        GLfloat mc[4] = {-1, -1, -1, -1};
        glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
        if (s_active_shader.uChanCtrl >= 0)
          glGetUniformiv(s_active_shader.id, s_active_shader.uChanCtrl, &cc0);
        if (s_active_shader.uMatColor >= 0)
          glGetUniformfv(s_active_shader.id, s_active_shader.uMatColor, mc);
        printf("    gpu prog=%u cur=%d locCC=%d cc0=%X locMat=%d mat0=(%.2f,%.2f,%.2f) batch=%d\n",
               s_active_shader.id, cur, s_active_shader.uChanCtrl, cc0, s_active_shader.uMatColor,
               mc[0], mc[1], mc[2], s_batch_open ? 1 : 0);
      }
      for (int li = 0; li < 2; ++li) {
        const float *L = g_state.lights[li];
        printf("    L%d cos=(%g,%g,%g) dist=(%g,%g,%g) pos=(%g,%g,%g) dir=(%g,%g,%g)\n", li, L[4],
               L[5], L[6], L[7], L[8], L[9], L[10], L[11], L[12], L[13], L[14], L[15]);
      }
      printf("    pe zmode=%06X cmode1=%06X ctrl=%06X ztex=%06X/%06X maps=%08X:%ux%uf%u %08X:%ux%uf%u %08X:%ux%uf%u\n",
             g_state.bp[0x40], g_state.bp[0x42], g_state.bp[0x43], g_state.bp[0xF4],
             g_state.bp[0xF5], g_state.texStages[0].base_addr, g_state.texStages[0].width,
             g_state.texStages[0].height, g_state.texStages[0].format,
             g_state.texStages[1].base_addr, g_state.texStages[1].width,
             g_state.texStages[1].height, g_state.texStages[1].format,
             g_state.texStages[2].base_addr, g_state.texStages[2].width,
             g_state.texStages[2].height, g_state.texStages[2].format);
      if ((g_state.bp[0x00] >> 16) & 7)
        printf("    ind n=%u cmd=%06X,%06X,%06X,%06X iref=%06X ss=%06X,%06X mtx=%06X %06X %06X | "
               "%06X %06X %06X\n",
               (g_state.bp[0x00] >> 16) & 7, g_state.bp[0x10], g_state.bp[0x11], g_state.bp[0x12],
               g_state.bp[0x13], g_state.bp[0x27], g_state.bp[0x25], g_state.bp[0x26],
               g_state.bp[0x06], g_state.bp[0x07], g_state.bp[0x08], g_state.bp[0x09],
               g_state.bp[0x0A], g_state.bp[0x0B]);
    }
    for (size_t vi = 0; vi < n && vi < 2; ++vi)
      printf("    n%zu has=%d pre=%d norm=(%.3f,%.3f,%.3f) raw=(%.3f,%.3f,%.3f) pmtx=%u\n", vi,
             v[vi].has_norm ? 1 : 0, v[vi].pre_xf ? 1 : 0, v[vi].norm[0], v[vi].norm[1],
             v[vi].norm[2], v[vi].raw_norm[0], v[vi].raw_norm[1], v[vi].raw_norm[2],
             (unsigned)v[vi].posMtxIdx);
    for (size_t vi = 0; vi < n && vi < 4; ++vi)
      printf("    v%zu pos=(%.1f,%.1f,%.1f) tex0=(%.4f,%.4f)%s col=(%.2f,%.2f,%.2f,%.2f)%s mtx=%u\n", vi,
             v[vi].pos[0], v[vi].pos[1], v[vi].pos[2], v[vi].tex[0][0], v[vi].tex[0][1],
             v[vi].has_tex[0] ? "" : "(none)", v[vi].color[0], v[vi].color[1],
             v[vi].color[2], v[vi].color[3], v[vi].has_color ? "" : "(none)",
             (unsigned)v[vi].texMtxIdx[0]);
    if (yuv_draw && n > 0) {
      BatchVertex bv = {};
      GenerateTexCoords(v[0], bv);
      printf("    texgen info=%08X,%08X post=%08X,%08X dual=%u idx=%u,%u tex1=(%.4f,%.4f)%s "
             "out0=(%.4f,%.4f,%.4f) out1=(%.4f,%.4f,%.4f)\n",
             g_state.xf[0x040], g_state.xf[0x041], g_state.xf[0x050], g_state.xf[0x051],
             g_state.xf[0x012], v[0].texMtxIdx[0], v[0].texMtxIdx[1], v[0].tex[1][0],
             v[0].tex[1][1], v[0].has_tex[1] ? "" : "(none)", bv.tc[0][0], bv.tc[0][1],
             bv.tc[0][2], bv.tc[1][0], bv.tc[1][1], bv.tc[1][2]);
      static int fs_dumps = 0;
      if (fs_dumps++ < 2) {
        auto src = GenerateTEVShader(g_state, cmd.prim_type);
        printf("[YUVFS]\n%s\n[/YUVFS]\n", src.fragment_source.c_str());
        printf("[YUVBP]");
        for (int r = 0xC0; r <= 0xCB; ++r) printf(" %02X=%06X", r, g_state.bp[r]);
        for (int r = 0x28; r <= 0x2B; ++r) printf(" %02X=%06X", r, g_state.bp[r]);
        for (int r = 0xF6; r <= 0xFD; ++r) printf(" %02X=%06X", r, g_state.bp[r]);
        printf("\n[YUVK]");
        for (int k = 0; k < 4; ++k)
          printf(" K%d=%06X/%06X C%d=%06X/%06X", k, g_state.tevKonstRA[k], g_state.tevKonstBG[k],
                 k, g_state.tevColorRA[k], g_state.tevColorBG[k]);
        printf("\n");
      }
      for (int m = 0; m < 2; ++m) {
        const float *mm = TexMatrix(RenderCtx(), g_state.posMatrices, v[0].texMtxIdx[m], 3);
        printf("    mtx%d=[%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]\n", m, mm[0], mm[1],
               mm[2], mm[3], mm[4], mm[5], mm[6], mm[7]);
      }
    }
    for (int s = 0; s < g_state.numTevStages && s < 16; ++s) {
      const auto &t = g_state.tevStages[s];
      const auto &tex = g_state.texStages[t.texMap & 7];
      printf("    st%d map=%d coord=%d chan=%d C(%d,%d,%d,%d) A(%d,%d,%d,%d) "
             "tex=%08X %ux%u f%d\n",
             s, t.texMap, t.texCoord, t.colorChan, t.colorInA, t.colorInB,
             t.colorInC, t.colorInD, t.alphaInA, t.alphaInB, t.alphaInC,
             t.alphaInD, tex.base_addr, tex.width, tex.height, tex.format);
      if (yuv_draw && tex.format == 1 && g_ctx_ptr) {
        // Mean and spread of the I8 plane as it sits in RAM.
        const uint32_t n = tex.width * tex.height;
        const uint8_t *p = g_ctx_ptr->mmu.ram_ptr(tex.base_addr & 0x3FFFFFFF, n);
        if (p) {
          uint64_t sum = 0;
          uint32_t lo = 255, hi = 0;
          for (uint32_t i = 0; i < n; ++i) {
            sum += p[i];
            lo = p[i] < lo ? p[i] : lo;
            hi = p[i] > hi ? p[i] : hi;
          }
          printf("        plane mean=%.1f min=%u max=%u\n", double(sum) / n, lo, hi);
          static int plane_dumps = 0;
          if (tex.width >= 336 && plane_dumps < 3) {
            ++plane_dumps;
            char name[64];
            std::snprintf(name, sizeof(name), "plane_%08X_%ux%u.raw", tex.base_addr, tex.width, tex.height);
            if (std::FILE *f = std::fopen(name, "wb")) {
              std::fwrite(p, 1, n, f);
              std::fclose(f);
            }
          }
        }
      }
    }
    fflush(stdout);
  }
#ifndef __ANDROID__
  if (s_copylog_draws && g_state.numTevStages == 4 && g_state.numTexGens == 2) {
    static int probes = 0;
    if (probes < 6) {
      FlushBatch();
      float d = -1;
      GLint vpv[4];
      glGetIntegerv(GL_VIEWPORT, vpv);
      glReadPixels(96 * nwii_efb_scale(), (kEfbHeight - 96) * nwii_efb_scale(), 1, 1,
                   GL_DEPTH_COMPONENT, GL_FLOAT, &d);
      GLboolean dt = glIsEnabled(GL_DEPTH_TEST);
      GLint df = 0;
      glGetIntegerv(GL_DEPTH_FUNC, &df);
      printf("[HEADPROBE] #%d depth(96,96)=%.4f test=%d func=%X glvp=%d,%d,%d,%d\n", probes, d, dt, df,
             vpv[0], vpv[1], vpv[2], vpv[3]);
      ++probes;
    }
  }
#endif
  if (s_copylog_draws) {
    char line[256];
    std::snprintf(line, sizeof(line),
                  "  draw prim=%02X n=%zu st=%d tg=%d ch=%d blend=%06X z=%06X cull=%d "
                  "persp=%d v0=(%.1f,%.1f,%.1f) tex0=%08X f%d %ux%u scis=%06X/%06X vp=%08X/%08X",
                  cmd.prim_type, n, g_state.numTevStages, g_state.numTexGens,
                  g_state.numChans, g_state.bp[0x41], g_state.bp[0x40], g_state.cullMode,
                  CurrentIsPerspective() ? 1 : 0, n ? v[0].pos[0] : 0.f,
                  n ? v[0].pos[1] : 0.f, n ? v[0].pos[2] : 0.f,
                  g_state.texStages[0].base_addr, g_state.texStages[0].format,
                  g_state.texStages[0].width, g_state.texStages[0].height,
                  g_state.bp[0x20], g_state.bp[0x21], g_state.xf[0x1D], g_state.xf[0x1E]);
    if (s_copylog_lines.size() < 400)
      s_copylog_lines.push_back(line);
  }
  if (s_skip_draw)
    return; // shader for this state not ready yet
  const uint32_t layout = CurrentLayout();
  if (layout != s_layout) {
    FlushBatch(); // drawn with the layout it was packed with
    s_layout = layout;
    s_stride = LayoutStride(layout);
  }
  EmitPrimitive(cmd);
  // NWII_PIXWATCH=x,y (EFB GL coords) during NWII_DUMPFRAME: report every
  // draw that changes that pixel.
  // Several points may be given separated by ';'. A point prefixed with '@'
  // is a 1280x800 screen point, mapped through the last display copy rect.
  static const char *s_pixwatch = NWII_GETENV("NWII_PIXWATCH");
  if (s_pixwatch && InDumpFrames(s_dump_frame)) {
    struct Pt { int x, y; bool screen; uint32_t last; };
    static std::vector<Pt> pts = [] {
      std::vector<Pt> r;
      const char *p = s_pixwatch;
      while (*p) {
        bool scr = false;
        if (*p == '@') { scr = true; ++p; }
        int x = 0, y = 0;
        if (std::sscanf(p, "%d,%d", &x, &y) == 2) r.push_back({x, y, scr, 0xFFFFFFFF});
        const char *semi = std::strchr(p, ';');
        if (!semi) break;
        p = semi + 1;
      }
      return r;
    }();
    FlushBatch();
    s_batch_open = false;
    static long s_pix_index = 0;
    ++s_pix_index;
    for (size_t pi = 0; pi < pts.size(); ++pi) {
    Pt &pt = pts[pi];
    int px = pt.x, py = pt.y;
    if (pt.screen) {
      const int S = nwii_efb_scale();
      const float ex = s_disp_sx + pt.x * (float)s_disp_sw / 1280.0f;
      const float ey = s_disp_sy + pt.y * (float)s_disp_sh / 800.0f;  // from top
      px = (int)(ex * S);
      py = (int)((kEfbHeight - ey) * S);
    }
    unsigned char c[4] = {0};
    glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
    uint32_t &last = pt.last;
    const uint32_t v = (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 | c[3];
    if (v != last) {
      printf("[PIX%zu %d,%d draw#%ld] ", pi, px, py, s_pix_index);
      GLint vp[4] = {0}, sc[4] = {0};
      glGetIntegerv(GL_VIEWPORT, vp);
      glGetIntegerv(GL_SCISSOR_BOX, sc);
      printf("[PIX] after draw: %08X (blend=%06X stages=%d tex0=%08X) sc20=%06X sc21=%06X off59=%06X "
             "glvp=%d,%d,%d,%d glsc=%d,%d,%d,%d(%d)\n",
             v, g_state.bp[0x41], g_state.numTevStages,
             g_state.texStages[g_state.tevStages[0].texMap & 7].base_addr, g_state.bp[0x20],
             g_state.bp[0x21], g_state.bp[0x59], vp[0], vp[1], vp[2], vp[3], sc[0], sc[1], sc[2],
             sc[3], (int)glIsEnabled(GL_SCISSOR_TEST));
      last = v;
    }
    }
  }
}

// NWII_DUMPFRAME=<n> dumps frame n+1; NWII_DUMPSPAN=<k> extends it to k frames.
// On-demand: creating <files>/dumpnow (checked every 30 frames) dumps the
// next DUMPSPAN frames; the file is deleted when the dump starts.
static bool InDumpFrames(long first) {
  static const long span = [] {
    const char *e = NWII_GETENV("NWII_DUMPSPAN");
    return e ? std::max(1L, std::strtol(e, nullptr, 10)) : 1L;
  }();
  const long f = (long)g_stat_frames;
  static long s_trig_first = -1000000, s_checked = -1;
  if (f != s_checked && (f % 30 == 0 || s_dump_request)) {
    s_checked = f;
    static const std::string s_trig = (std::filesystem::path(nwii::runtime::Config::get().game_dir)
                                           .parent_path() / "dumpnow").string();
    std::error_code ec;
    if (s_dump_request || std::filesystem::exists(s_trig, ec)) {
      if (s_dump_request) printf("[AUTODUMP] dark display frame\n");
      s_dump_request = false;
      std::remove(s_trig.c_str());
      s_trig_first = f;
      // Each on-demand dump goes to its own file, flushed, so nothing is
      // lost in stdout buffers: files/dump<N>.log.
      ++s_dump_id;
      std::fflush(stdout);
      const std::string log = (std::filesystem::path(s_trig).parent_path() /
                               ("dump" + std::to_string(s_dump_id) + ".log")).string();
      if (std::freopen(log.c_str(), "w", stdout))
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
      printf("[DUMPNOW] dumping frames %ld..%ld (display copy src=%d,%d %dx%d)\n", f + 1, f + span,
             s_disp_sx, s_disp_sy, s_disp_sw, s_disp_sh);
      std::fflush(stdout);
    }
  }
  if (f >= s_trig_first + 1 && f < s_trig_first + 1 + span) return true;
  if (f == s_trig_first + 1 + span) std::fflush(stdout);
  return first >= 0 && f >= first + 1 && f < first + 1 + span;
}

static void SetupDrawState(const GXCommand &cmd) {
  static const bool use_shader = (NWII_GETENV("NWII_NOSHADER") == nullptr);
  if (!use_shader)
    return;

  uint64_t hash = g_state.GetShaderHash(cmd.prim_type);

  if (!g_stat_hash0)
    g_stat_hash0 = hash;
  g_stat_shaders = (uint64_t)s_shader_cache.size();
  s_skip_draw = false;
  auto it = s_shader_cache.find(hash);
  if (it != s_shader_cache.end()) {
    s_active_shader = it->second;
  } else if (s_shader_budget_enabled &&
             s_compiles_this_frame >= kMaxCompilesPerFrame) {
    // Opt-in (NWII_SHADERBUDGET=1): skip the draw while out of compile
    // budget. Off by default: render-to-texture work done once (Mii face
    // icons drawn and copied in a single frame) stayed blank forever when
    // its draws were skipped.
    s_skip_draw = true;
    return;
  } else {
    ++s_compiles_this_frame;
    // NWII_HITCHLOG: program creation (binary or compile+link) time.
    nwii::hitch::Scope hitch_sh(nwii::hitch::g.shader_us);
    nwii::hitch::add(nwii::hitch::g.shaders);
    if (GLuint cached = ShaderFromCache(hash)) {
      nwii::hitch::add(nwii::hitch::g.shader_bins);
      GLShader csh = {};
      csh.id = cached;
      InitShaderUniforms(csh);
      if (s_shader_cache.size() >= 1024) {
        nwii::hitch::add(nwii::hitch::g.shader_flush);
        for (auto &e : s_shader_cache)
          if (e.second.id)
            glDeleteProgram(e.second.id);
        s_shader_cache.clear();
        s_ucache.clear();
        s_uc_cur = nullptr;
      }
      s_shader_cache[hash] = csh;
      s_active_shader = csh;
    } else {
    auto src = GenerateTEVShader(g_state, cmd.prim_type);
    static const bool s_shdump1 = NWII_GETENV("NWII_SHADERDUMP") != nullptr;
    if (s_shdump1) {
      static int sn = 0;
      // NWII_SHADERDUMP=ind: only shaders with indirect texturing.
      static const bool ind_only = std::strcmp(NWII_GETENV("NWII_SHADERDUMP"), "ind") == 0;
      if ((!ind_only || src.fragment_source.find("iind0") != std::string::npos) && sn++ < 3)
        printf("[SHADER %d] ==== FS ====\n%s\n============\n", sn,
               src.fragment_source.c_str());
    }
    GLShader sh = {};
    sh.uProjMtx = -1;
    sh.uDepth = -1;
    for (int i = 0; i < 8; i++) {
      sh.uTex[i] = -1;
    }
    sh.uTevColor = sh.uTevKColor = -1;
    sh.id =
        CompileShader(src.vertex_source.c_str(), src.fragment_source.c_str());
    static const bool s_shdump2 = NWII_GETENV("NWII_SHADERDUMP") != nullptr;
    if (s_shdump2) {
      static int vn2 = 0;
      if (vn2++ < 1) {
        printf("==== VS ====\n%s\n", src.vertex_source.c_str());
        GLint ok = 0;
        glGetProgramiv(sh.id, GL_LINK_STATUS, &ok);
        printf("link=%d\n", ok);
        char log[1024] = {0};
        GLsizei n = 0;
        glGetProgramInfoLog(sh.id, 1023, &n, log);
        if (n)
          printf("proglog: %s\n", log);
        GLint na = 0;
        glGetProgramiv(sh.id, GL_ACTIVE_UNIFORMS, &na);
        printf("active uniforms=%d:", na);
        for (GLint i = 0; i < na; i++) {
          char nm[64];
          GLsizei len;
          GLint sz;
          GLenum ty;
          glGetActiveUniform(sh.id, i, 63, &len, &sz, &ty, nm);
          printf(" %s", nm);
        }
        printf("\n");
      }
    }
    InitShaderUniforms(sh);
    ShaderCacheStore(hash, sh.id);

    // Safety cap: every GL program costs driver memory, and on the tablet
    // an unbounded cache ends with Android killing the app.
    if (s_shader_cache.size() >= 1024) {
      nwii::hitch::add(nwii::hitch::g.shader_flush);
      for (auto &e : s_shader_cache)
        if (e.second.id)
          glDeleteProgram(e.second.id);
      s_shader_cache.clear();
      s_ucache.clear();
      s_uc_cur = nullptr;
    }
    s_shader_cache[hash] = sh;
    s_active_shader = sh;
    if (gx_trace())
      printf("[GXTRACE] Compiled new shader! Hash: %llx\n",
             (unsigned long long)hash);
    }
  }

  {
    GLint cur = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    if ((GLuint)cur != s_active_shader.id)
      GLC_USE_PROGRAM(s_active_shader.id);
  }
  ApplyProjection(s_active_shader.uProjMtx);
  ApplyZMode();
  ApplyBlend();
  ApplyCullMode();
  ApplyViewport();
  ApplyScissor();
  if (s_active_shader.uDepth >= 0) {
    // GX depth = farZ + zRange * z_clip (XF 0x1C, 0x1F, in 1/2^24 units),
    // as Dolphin computes it. RFL draws Mii heads with its own depth range;
    // without it they lost the depth test against what the frame held.
    float zrange, farz;
    std::memcpy(&zrange, &g_state.xf[0x1C], 4);
    std::memcpy(&farz, &g_state.xf[0x1F], 4);
    if (!(zrange > 0.0f) || zrange > 33554432.0f || !(farz >= 0.0f) || farz > 33554432.0f) {
      zrange = 16777216.0f;
      farz = 16777216.0f;
    }
    const float dz[2] = {farz / 16777216.0f, zrange / 16777216.0f};
    static const long s_zdbg = [] {
      const char *e = NWII_GETENV("NWII_ZDBG");
      return e ? std::strtol(e, nullptr, 10) : -1L;
    }();
    if (s_zdbg >= 0 && g_state.projType == 1 && g_state.zMode.enable &&
        dz[0] > 0.105f && dz[0] < 0.115f) {
      static int n = 0;
      if (n++ < 80) {
        const float *sp = g_state.projection;
        float vz = s_batch_verts ? BatchVertexZ(0) : 0.f;
        printf("[ZDBG] f=%llu zmode=%06X proj4,5=%g,%g far=%g range=%g v0.z=%g verts=%zu xfmtx=%u\n",
               (unsigned long long)g_stat_frames, g_state.bp[0x40], sp[4], sp[5], dz[0], dz[1], vz,
               s_batch_verts, g_state.xf[0x18] & 0x3F);
#ifndef __ANDROID__
        if (n == 1 || n == 40) {
          std::vector<float> d(640 * 528);
          glReadPixels(0, 0, 640, 528, GL_DEPTH_COMPONENT, GL_FLOAT, d.data());
          char nm[32];
          std::snprintf(nm, sizeof(nm), "zdump_%02d.pgm", n);
          if (std::FILE *f = std::fopen(nm, "wb")) {
            std::fprintf(f, "P5 640 528 255\n");
            for (int y = 527; y >= 0; --y)
              for (int x = 0; x < 640; ++x) {
                const float v = d[y * 640 + x];
                // 0..0.2 stretched: the 2D layers live there.
                std::fputc(v >= 0.2f ? 255 : (int)(v / 0.2f * 254.f), f);
              }
            std::fclose(f);
          }
        }
#endif
      }
    }
    if (UniformChanged(s_active_shader.id, s_active_shader.uDepth, dz, sizeof(dz)))
      glUniform2f(s_active_shader.uDepth, dz[0], dz[1]);
  }

  for (int i = 0; i < 8; ++i) {
    if (g_state.texStages[i].base_addr != 0 && s_active_shader.uTex[i] >= 0) {
      if (UniformChanged(s_active_shader.id, s_active_shader.uTex[i], &i, sizeof(i)))
        glUniform1i(s_active_shader.uTex[i], i);
    }
  }
  if (s_active_shader.uLodBias >= 0 &&
      UniformChanged(s_active_shader.id, s_active_shader.uLodBias, s_lod_bias, sizeof(s_lod_bias)))
    glUniform1fv(s_active_shader.uLodBias, 8, s_lod_bias);

  // XF channel state changes every frame (material fades, light motion), so
  // it is uploaded per draw run rather than baked into the shader.
  {
    auto unpack = [](uint32_t c, float *o) {
      o[0] = ((c >> 24) & 0xFF) / 255.f;
      o[1] = ((c >> 16) & 0xFF) / 255.f;
      o[2] = ((c >> 8) & 0xFF) / 255.f;
      o[3] = (c & 0xFF) / 255.f;
    };
    float mat[8], amb[8];
    unpack(g_state.xf[0x00C], mat);
    unpack(g_state.xf[0x00D], mat + 4);
    unpack(g_state.xf[0x00A], amb);
    unpack(g_state.xf[0x00B], amb + 4);
    if (s_active_shader.uMatColor >= 0)
      if (UniformChanged(s_active_shader.id, s_active_shader.uMatColor, mat, sizeof(mat))) glUniform4fv(s_active_shader.uMatColor, 2, mat);
    if (s_active_shader.uAmbColor >= 0)
      if (UniformChanged(s_active_shader.id, s_active_shader.uAmbColor, amb, sizeof(amb))) glUniform4fv(s_active_shader.uAmbColor, 2, amb);
    if (s_active_shader.uChanCtrl >= 0) {
      GLint cc[4] = {(GLint)g_state.xf[0x00E], (GLint)g_state.xf[0x00F],
                     (GLint)g_state.xf[0x010], (GLint)g_state.xf[0x011]};
      if (UniformChanged(s_active_shader.id, s_active_shader.uChanCtrl, cc, sizeof(cc))) glUniform1iv(s_active_shader.uChanCtrl, 4, cc);
    }
    float lcol[32], lpos[32], ldir[32], lcos[32], ldist[32];
    for (int i = 0; i < 8; i++) {
      const float *L = g_state.lights[i];
      uint32_t c;
      std::memcpy(&c, &L[3], 4);
      unpack(c, lcol + i * 4);
      lcos[i * 4 + 0] = L[4]; lcos[i * 4 + 1] = L[5]; lcos[i * 4 + 2] = L[6];
      lcos[i * 4 + 3] = 0.f;
      ldist[i * 4 + 0] = L[7]; ldist[i * 4 + 1] = L[8]; ldist[i * 4 + 2] = L[9];
      ldist[i * 4 + 3] = 0.f;
      lpos[i * 4 + 0] = L[10]; lpos[i * 4 + 1] = L[11]; lpos[i * 4 + 2] = L[12];
      lpos[i * 4 + 3] = 0.f;
      ldir[i * 4 + 0] = L[13]; ldir[i * 4 + 1] = L[14]; ldir[i * 4 + 2] = L[15];
      ldir[i * 4 + 3] = 0.f;
    }
    if (s_active_shader.uLightCol >= 0)
      if (UniformChanged(s_active_shader.id, s_active_shader.uLightCol, lcol, sizeof(lcol))) glUniform4fv(s_active_shader.uLightCol, 8, lcol);
    if (s_active_shader.uLightPos >= 0)
      if (UniformChanged(s_active_shader.id, s_active_shader.uLightPos, lpos, sizeof(lpos))) glUniform4fv(s_active_shader.uLightPos, 8, lpos);
    if (s_active_shader.uLightDir >= 0)
      if (UniformChanged(s_active_shader.id, s_active_shader.uLightDir, ldir, sizeof(ldir))) glUniform4fv(s_active_shader.uLightDir, 8, ldir);
    if (s_active_shader.uLightCosAtt >= 0)
      if (UniformChanged(s_active_shader.id, s_active_shader.uLightCosAtt, lcos, sizeof(lcos))) glUniform4fv(s_active_shader.uLightCosAtt, 8, lcos);
    if (s_active_shader.uLightDistAtt >= 0)
      if (UniformChanged(s_active_shader.id, s_active_shader.uLightDistAtt, ldist, sizeof(ldist))) glUniform4fv(s_active_shader.uLightDistAtt, 8, ldist);
    if (s_active_shader.uDstAlpha >= 0) {
      // Constant destination alpha (BP 0x42 bit 8). Without dual-source
      // blending the shader alpha can only be replaced when blending does
      // not need the TEV alpha as a factor.
      const uint32_t cm1 = g_state.bp[0x42], cm0 = g_state.bp[0x41];
      bool on = (cm1 >> 8) & 1;
      if (on && (cm0 & 1)) {
        const int sf = (cm0 >> 8) & 7, df = (cm0 >> 5) & 7;
        if (sf == 4 || sf == 5 || df == 4 || df == 5)
          on = false;
      }
      const float da[2] = {on ? 1.0f : 0.0f, (cm1 & 0xFF) / 255.0f};
      if (UniformChanged(s_active_shader.id, s_active_shader.uDstAlpha, da, sizeof(da)))
        glUniform2f(s_active_shader.uDstAlpha, da[0], da[1]);
    }
  }

  float kcolor[16] = {0};
  float color[16] = {0};


  auto decode11 = [](uint32_t val, int shift) -> float {
    int v = (val >> shift) & 0x7FF;
    if (v & 0x400)
      v |= ~0x7FF;
    return (float)v / 255.0f;
  };

  // Colour registers and konst colours come from their own banks; konst
  // values are unsigned 8-bit.
  auto decode8 = [](uint32_t val, int shift) -> float {
    return (float)((val >> shift) & 0xFF) / 255.0f;
  };
  for (int i = 0; i < 4; i++) {
    const uint32_t ra = g_state.tevColorRA[i], bg = g_state.tevColorBG[i];
    color[i * 4 + 0] = decode11(ra, 0);
    color[i * 4 + 3] = decode11(ra, 12);
    color[i * 4 + 2] = decode11(bg, 0);
    color[i * 4 + 1] = decode11(bg, 12);
    const uint32_t kra = g_state.tevKonstRA[i], kbg = g_state.tevKonstBG[i];
    kcolor[i * 4 + 0] = decode8(kra, 0);
    kcolor[i * 4 + 3] = decode8(kra, 12);
    kcolor[i * 4 + 2] = decode8(kbg, 0);
    kcolor[i * 4 + 1] = decode8(kbg, 12);
  }

  static const bool s_tevtrace = NWII_GETENV("NWII_TEVTRACE") != nullptr;
  if (s_tevtrace) {
    static int tn = 0;
    if (tn++ < 4)
      printf("[TEV] bp E0=%06X E1=%06X E2=%06X E3=%06X | "
             "color0=(%.2f,%.2f,%.2f,%.2f) color1=(%.2f,%.2f,%.2f,%.2f)\n",
             g_state.bp[0xE0], g_state.bp[0xE1], g_state.bp[0xE2],
             g_state.bp[0xE3], color[0], color[1], color[2], color[3], color[4],
             color[5], color[6], color[7]);
  }
  if (s_active_shader.uTevKColor >= 0)
    if (UniformChanged(s_active_shader.id, s_active_shader.uTevKColor, kcolor, sizeof(kcolor))) glUniform4fv(s_active_shader.uTevKColor, 4, kcolor);
  if (s_active_shader.uTevColor >= 0)
    if (UniformChanged(s_active_shader.id, s_active_shader.uTevColor, color, sizeof(color))) glUniform4fv(s_active_shader.uTevColor, 4, color);
}

// GX sampler state (TX_SETMODE0/1) as one GL sampler object per texture
// unit, updated only when the mode changes. Textures used to be sampled
// with GL_NEAREST and GL_REPEAT whatever the game asked: blocky, shimmering
// textures and wrong edges where the game clamps or mirrors.
// NWII_TEXNEAREST=1 restores the old sampling.
// GX LOD bias (TexMode0 bits 9-16, s2.5) per tex map, set where the batch's
// textures are bound and uploaded as uLodBias by SetupDrawState. GLES has no
// sampler LOD bias, so the TEV shader passes it to texture(). Only textures
// with mip levels get it (EFB copies and single-level textures stay at 0).
// TexMode0 (BP 0x80-0x83/0xA0-0xA3) changes break the batch, so one value
// per batch is exact. NWII_NOLODBIAS=1: no bias. (s_lod_bias is declared
// with s_active_shader.)

static float GxLodBias(const TexStage &stage, GLuint tex) {
  static const bool s_off = NWII_GETENV("NWII_NOLODBIAS") != nullptr;
  if (s_off || !tex)
    return 0.0f;
  auto &tc = nwii::runtime::hle::TextureCache::get();
  if (tc.find_efb_texture(stage.base_addr) == tex || tc.levels(tex) <= 0)
    return 0.0f;
  return (float)(int8_t)((stage.mode0 >> 9) & 0xFF) / 32.0f;
}

static void ApplySampler(int unit, const TexStage &stage, GLuint tex) {
  static GLuint s_samplers[8] = {};
  static uint64_t s_key[8];
  static const bool s_nearest = NWII_GETENV("NWII_TEXNEAREST") != nullptr;
  if (s_nearest || unit < 0 || unit >= 8)
    return;
  if (!s_samplers[unit]) {
    glGenSamplers(1, &s_samplers[unit]);
    s_key[unit] = ~0ull;
  }
  // EFB copies keep the sampling set on the texture at copy time (linear,
  // repeat): with the game's sampler state they showed coloured speckles
  // on the road and karts (NWII_TEXDBG phase 1 isolated it).
  if (nwii::runtime::hle::TextureCache::get().find_efb_texture(stage.base_addr) == tex) {
    glBindSampler(unit, 0);
    return;
  }
  const int levels = nwii::runtime::hle::TextureCache::get().levels(tex);
  uint32_t m0 = stage.mode0, m1 = stage.mode1;
  if (NWII_GETENV("NWII_LODLOG")) {
    static std::vector<uint32_t> seen;
    const uint32_t k = (m0 >> 8) & 0x3FFF;
    if (seen.size() < 40 && std::find(seen.begin(), seen.end(), k) == seen.end()) {
      seen.push_back(k);
      printf("[LODLOG] bias=%d/32 diag=%u aniso=%u clamp=%u levels=%d %ux%u f%u m1=%06X\n",
             (int)(int8_t)((m0 >> 9) & 0xFF), (m0 >> 8) & 1, (m0 >> 19) & 3, (m0 >> 21) & 1,
             levels, stage.width, stage.height, stage.format, m1);
    }
  }
  if (NWII_GETENV("NWII_TEXFMTDBG") && stage.format == 6) {
    static std::vector<uint64_t> seen6;
    const uint64_t k6 = (uint64_t)stage.base_addr << 24 ^ (uint64_t)stage.width << 12 ^ stage.height ^
                        (uint64_t)unit << 60;
    if (seen6.size() < 64 && std::find(seen6.begin(), seen6.end(), k6) == seen6.end()) {
      seen6.push_back(k6);
      printf("[RGBA8] unit=%d addr=%08X %ux%u m0=%06X tex=%u efb=%u\n", unit, stage.base_addr,
             stage.width, stage.height, m0, tex,
             nwii::runtime::hle::TextureCache::get().find_efb_texture(stage.base_addr));
    }
  }
  if (NWII_GETENV("NWII_TEXFMTDBG") && stage.format == 6 && stage.width == 32) {
    // One line per distinct GX setup that samples this texture.
    static std::vector<uint64_t> seen;
    uint64_t k = 1469598103934665603ull;
    auto mix = [&](uint32_t v) { k = (k ^ v) * 1099511628211ull; };
    mix((uint32_t)unit); mix(g_state.bp[0x00]); mix(g_state.bp[0x27]);
    for (int r = 0x10; r <= 0x1F; ++r) mix(g_state.bp[r]);
    for (int r = 0x28; r <= 0x2F; ++r) mix(g_state.bp[r]);
    for (int r = 0xC0; r <= 0xDF; ++r) mix(g_state.bp[r]);
    for (int r = 0xF6; r <= 0xFD; ++r) mix(g_state.bp[r]);
    for (int r = 0x40; r <= 0x47; ++r) mix(g_state.xf[r]);
    for (int r = 0x0E; r <= 0x11; ++r) mix(g_state.xf[r]);
    if (seen.size() < 24 && std::find(seen.begin(), seen.end(), k) == seen.end()) {
      seen.push_back(k);
      printf("[SMPDBG] unit=%d m0=%06X gen=%06X iref=%06X", unit, m0, g_state.bp[0x00] & 0xFFFFFF,
             g_state.bp[0x27] & 0xFFFFFF);
      printf(" ind=");
      for (int r = 0x10; r <= 0x1F; ++r) printf("%06X,", g_state.bp[r] & 0xFFFFFF);
      printf(" ord=");
      for (int r = 0x28; r <= 0x2F; ++r) printf("%06X,", g_state.bp[r] & 0xFFFFFF);
      printf(" env=");
      for (int r = 0xC0; r <= 0xDF; ++r) printf("%06X,", g_state.bp[r] & 0xFFFFFF);
      printf(" ksel=");
      for (int r = 0xF6; r <= 0xFD; ++r) printf("%06X,", g_state.bp[r] & 0xFFFFFF);
      printf(" tg=");
      for (int r = 0x40; r <= 0x47; ++r) printf("%08X,", g_state.xf[r]);
      printf(" chan=%08X,%08X,%08X,%08X\n", g_state.xf[0x0E], g_state.xf[0x0F], g_state.xf[0x10],
             g_state.xf[0x11]);
    }
  }
  // NWII_TEXDBG=1 (diagnostics): every 12 s switch which textures are
  // filtered: 0 all as the game asks, 1 EFB copies nearest, 2 indirect
  // maps nearest, 3 all nearest.
  static const bool s_dbg = NWII_GETENV("NWII_TEXDBG") != nullptr;
  if (s_dbg) {
    static const auto t0 = std::chrono::steady_clock::now();
    const int phase = (int)(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now() - t0).count() / 12 % 4);
    bool nearest = phase == 3;
    if (phase == 1)
      nearest = nwii::runtime::hle::TextureCache::get().find_efb_texture(stage.base_addr) != 0;
    if (phase == 2) {
      const int numInd = (int)((g_state.bp[0x00] >> 16) & 7);
      for (int j = 0; j < numInd && j < 4; ++j)
        if ((int)((g_state.bp[0x27] >> (6 * j)) & 7) == unit) nearest = true;
    }
    if (nearest) m0 &= ~((1u << 4) | (7u << 5));
  }
  // NWII_TEXFMTDBG=1 (diagnostics): every 4 s force nearest on one group
  // of texture formats: 0 none, 1 I4-IA8, 2 RGB565-RGBA8, 3 all.
  static const bool s_fdbg = NWII_GETENV("NWII_TEXFMTDBG") != nullptr;
  if (s_fdbg) {
    // Wall-clock phase, so screenshots taken with `date +%s` map to it.
    const int phase = (int)(std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count() / 3 % 6);
    const int f = stage.format;
    const bool small = stage.width <= 32 || stage.height <= 32;
    const bool rgb = f >= 4 && f <= 6;
    const bool nearest = (phase == 1 && f == 4) || (phase == 2 && f == 5) ||
                         (phase == 3 && f == 6) || (phase == 4 && rgb && small) ||
                         (phase == 5 && rgb && !small);
    if (nearest) m0 &= ~((1u << 4) | (7u << 5));
  }
  const int lod_shift = nwii::runtime::hle::TextureCache::get().lod_shift(tex);
  const uint64_t key = (uint64_t)(m0 & 0x1FF) | ((uint64_t)(m1 & 0xFFFF) << 9) |
                       ((uint64_t)(levels > 0) << 25) | ((uint64_t)lod_shift << 26);
  if (key != s_key[unit]) {
    s_key[unit] = key;
    const GLuint s = s_samplers[unit];
    static const GLint kWrap[4] = {GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_REPEAT};
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, kWrap[m0 & 3]);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, kWrap[(m0 >> 2) & 3]);
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, (m0 >> 4) & 1 ? GL_LINEAR : GL_NEAREST);
    // Min filter: bit 2 linear within a level, bits 0-1 mip mode
    // (0 none, 1 nearest mip, 2 linear between mips).
    const uint32_t mf = (m0 >> 5) & 7;
    const bool lin = (mf & 4) != 0;
    const uint32_t mip = levels > 0 ? (mf & 3) : 0;
    GLint min = lin ? GL_LINEAR : GL_NEAREST;
    if (mip == 1) min = lin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else if (mip >= 2) min = lin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, min);
    glSamplerParameterf(s, GL_TEXTURE_MIN_LOD, (float)(m1 & 0xFF) / 16.0f);
    // A texture-pack replacement 2^shift times larger has that many more levels.
    glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, (float)((m1 >> 8) & 0xFF) / 16.0f + lod_shift);
  }
  glBindSampler(unit, s_samplers[unit]);
}

// Whether a non-draw command must close the open vertex batch (written
// with Nemotron Ultra). Vertices are transformed on the CPU when a draw is
// emitted, so matrix memory writes (XF 0x000-0x0FF, 0x400-0x45F,
// 0x500-0x5FF) never need one; other XF writes and the pure-state BP
// registers need one only when they change a value. Menus issue thousands of
// draws per frame separated by such writes: each used to become its own GL
// draw. NWII_FLUSHALL=1 flushes on every command as before.
static uint32_t s_rbp[256];        // BP values as applied by this loop
static bool s_rbp_known[256];      // (g_state.bp is also seeded at parse time)
static uint64_t s_ds_draws, s_ds_flushes, s_ds_skip_mtx, s_ds_skip_xf, s_ds_skip_bp;
static std::unordered_map<uint32_t, uint64_t> s_ds_reason; // type<<16|reg -> batch breaks
static uint64_t s_ds_newstate; // breaks from prim type / layout changes

static bool IsPureStateBP(uint8_t reg) {
  return reg == 0x00 || (reg >= 0x06 && reg <= 0x43) || reg == 0x59 ||
         (reg >= 0x80 && reg <= 0xBF) || (reg >= 0xC0 && reg != 0xFE);
}

static bool CommandNeedsFlush(const GXCommand &cmd) {
  static const bool s_all = NWII_GETENV("NWII_FLUSHALL") != nullptr;
  if (s_all)
    return true;
  if (cmd.type == GXCommandType::XFRegister) {
    bool only_mtx = true;
    for (size_t i = 0; i < cmd.payload.size(); ++i) {
      const int a = cmd.reg + (int)i;
      if (a <= 0x0FF || (a >= 0x400 && a <= 0x45F) || (a >= 0x500 && a <= 0x5FF))
        continue;
      only_mtx = false;
      const void *cur = nullptr;
      if (a >= 0x600 && a <= 0x67F)
        cur = &g_state.lights[(a - 0x600) / 16][(a - 0x600) % 16];
      else if (a >= 0x1000 && a < 0x1100)
        cur = &g_state.xf[a - 0x1000];
      if (!cur || std::memcmp(cur, &cmd.payload[i], 4) != 0)
        return true;
      // The projection (0x1020-0x1026) is also kept in g_state.projection;
      // xf[] holds the same raw words, so comparing xf[] covers it.
    }
    ++(only_mtx ? s_ds_skip_mtx : s_ds_skip_xf);
    return false;
  }
  // CP writes (vertex descriptors, array bases) only matter to the parser,
  // which has already decoded the vertices; the layout change they may imply
  // is caught by DrawPrimitive. They broke ~40% of race batches.
  if (cmd.type == GXCommandType::CPRegister)
    return false;
  if (cmd.type == GXCommandType::BPRegister) {
    const uint8_t reg = (uint8_t)cmd.reg;
    if (IsPureStateBP(reg) && s_rbp_known[reg] && s_rbp[reg] == cmd.val) {
      ++s_ds_skip_bp;
      return false;
    }
    return true;
  }
  return true;
}

// Indexed (written with Gemini): each GX vertex is packed and shaded once;
// quads, strips and fans become 16-bit indices. Non-indexed lists repeated
// every strip vertex ~3 times, and on the Mali the race is bound by vertex
// shading and tiling, not by fragments. NWII_NOINDEX=1: old lists.
// Packer thread (written with Gemini): gx.cpp packs a whole frame's vertices
// on its own thread with PackFrame, replaying the frame's XF and BP 0x00
// writes into its own state, and sets these around Render; EmitPrimitive
// then copies a draw's packed vertices instead of building them.
// NWII_PACKCHECK=1 builds them too and compares. NWII_NOPACKER=1: off.
const PackedFrame *g_pack = nullptr;
const GXCommand *g_pack_base = nullptr;
size_t g_pack_n = 0;

void PackFrame(const std::vector<GXCommand> &frame, PackedFrame &out) {
  struct PackerState {
    uint32_t xf[256]{};
    float pos[256]{};
    float nrm[96]{};
    float post[256]{};
    int numTexGens = 0;
    uint64_t pos_rows = 0;
    uint64_t post_rows = 0;
  };
  static PackerState s_pk;

  out.bytes.clear();
  out.off.resize(frame.size());
  out.layout.resize(frame.size());

  size_t total_verts = 0;
  for (const auto &cmd : frame) {
    if (cmd.type == GXCommandType::DrawPrimitive)
      total_verts += cmd.vertices.size();
  }
  out.bytes.reserve(total_verts * 64);

  for (size_t cmd_idx = 0; cmd_idx < frame.size(); ++cmd_idx) {
    const auto &cmd = frame[cmd_idx];
    if (cmd.type == GXCommandType::XFRegister) {
      int addr = cmd.reg;
      for (size_t i = 0; i < cmd.payload.size(); ++i) {
        int current_addr = addr + (int)i;
        if (current_addr >= 0x1000 && current_addr < 0x1000 + 256) {
          std::memcpy(&s_pk.xf[current_addr - 0x1000], &cmd.payload[i], 4);
        }
        if (current_addr >= 0x0000 && current_addr <= 0x00FF) {
          s_pk.pos[current_addr] = cmd.payload[i];
          s_pk.pos_rows |= 1ull << (current_addr / 4);
        } else if (current_addr >= 0x0400 && current_addr <= 0x045F) {
          s_pk.nrm[current_addr - 0x0400] = cmd.payload[i];
        } else if (current_addr >= 0x0500 && current_addr <= 0x05FF) {
          s_pk.post[current_addr - 0x0500] = cmd.payload[i];
          s_pk.post_rows |= 1ull << ((current_addr - 0x0500) / 4);
        }
      }
      out.off[cmd_idx] = UINT32_MAX;
      out.layout[cmd_idx] = 0;
    } else if (cmd.type == GXCommandType::BPRegister) {
      if ((uint8_t)cmd.reg == 0x00) {
        s_pk.numTexGens = (cmd.val & 0xF);
      }
      out.off[cmd_idx] = UINT32_MAX;
      out.layout[cmd_idx] = 0;
    } else if (cmd.type == GXCommandType::DrawPrimitive) {
      const bool lit = ((s_pk.xf[0x00E] | s_pk.xf[0x00F] | s_pk.xf[0x010] | s_pk.xf[0x011]) & 2) != 0;
      const uint32_t ntc = s_pk.numTexGens > 8 ? 8 : s_pk.numTexGens;
      const uint32_t layout = (lit ? 1u : 0u) | (ntc << 1);
      const uint32_t stride = LayoutStride(layout);

      PackCtx ctx;
      ctx.xf = s_pk.xf;
      ctx.pos = s_pk.pos;
      ctx.nrm = s_pk.nrm;
      ctx.post = s_pk.post;
      ctx.numTexGens = s_pk.numTexGens;
      ctx.pos_rows = s_pk.pos_rows;
      ctx.post_rows = s_pk.post_rows;
      ctx.layout = layout;
      ctx.stride = stride;
      PrepareTexGen(ctx);

      const uint32_t start_off = static_cast<uint32_t>(out.bytes.size());
      out.off[cmd_idx] = start_off;
      out.layout[cmd_idx] = static_cast<uint8_t>(layout);

      const size_t n = cmd.vertices.size();
      out.bytes.resize(start_off + n * stride);
      uint8_t *p = out.bytes.data() + start_off;
      for (size_t i = 0; i < n; ++i) {
        BuildVertex(ctx, cmd.vertices[i], p + i * stride);
      }
    } else {
      out.off[cmd_idx] = UINT32_MAX;
      out.layout[cmd_idx] = 0;
    }
  }
}

static void EmitPrimitive(const GXCommand &cmd) {
  const auto &v = cmd.vertices;
  const size_t n = v.size();
  const size_t st = s_stride;
  PackCtx &rc = RenderCtx();
  PrepareTexGen(rc);

  const bool can_use_packed = g_pack && (&cmd >= g_pack_base) && (&cmd < g_pack_base + g_pack_n);
  const size_t cmd_idx = can_use_packed ? static_cast<size_t>(&cmd - g_pack_base) : 0;
  const uint32_t off = can_use_packed ? g_pack->off[cmd_idx] : UINT32_MAX;
  const uint8_t p_layout = can_use_packed ? g_pack->layout[cmd_idx] : 0;
  const bool valid_pack = can_use_packed && off != UINT32_MAX && p_layout == s_layout;

  static const bool s_packcheck = NWII_GETENV("NWII_PACKCHECK") != nullptr;
  if (s_packcheck && can_use_packed && off != UINT32_MAX) {
    static uint64_t s_chk_count = 0, s_chk_bad = 0, s_chk_layout_bad = 0;
    if (p_layout != s_layout) {
      s_chk_layout_bad++;
    } else {
      s_chk_count++;
      static std::vector<uint8_t> s_chk_scratch;
      if (s_chk_scratch.size() < n * st) s_chk_scratch.resize(n * st * 2);
      for (size_t i = 0; i < n; ++i)
        BuildVertex(rc, v[i], s_chk_scratch.data() + i * st);

      const uint8_t *packed_ptr = g_pack->bytes.data() + off;
      if (std::memcmp(packed_ptr, s_chk_scratch.data(), n * st) != 0) {
        s_chk_bad++;
        if (s_chk_bad <= 5) {
          size_t diff_off = 0;
          for (; diff_off < n * st; ++diff_off) {
            if (packed_ptr[diff_off] != s_chk_scratch[diff_off]) break;
          }
          printf("[PACKCHK] Draw mismatch at byte %zu (cmd %zu)\n", diff_off, cmd_idx);
          fflush(stdout);
        }
      }
      if (s_chk_count % 2000 == 0) {
        printf("[PACKCHK] checked=%llu bad=%llu layout_bad=%llu\n",
               (unsigned long long)s_chk_count, (unsigned long long)s_chk_bad,
               (unsigned long long)s_chk_layout_bad);
        fflush(stdout);
      }
    }
  }

  static const bool s_noindex = NWII_GETENV("NWII_NOINDEX") != nullptr;
  if (s_noindex) {
    if (cmd.prim_type == 0x90) {
      uint8_t *out = BatchReserve(n);
      for (size_t i = 0; i < n; ++i)
        BuildVertex(rc, v[i], out + i * st);
      BatchCommit(n);
      return;
    }
    size_t outn = 0;
    if (cmd.prim_type == 0x80)
      outn = (n / 4) * 6;
    else if (cmd.prim_type == 0x98 || cmd.prim_type == 0xA0)
      outn = n >= 3 ? (n - 2) * 3 : 0;
    if (outn == 0)
      return;
    static std::vector<uint8_t> s_scratch;
    if (s_scratch.size() < n * st)
      s_scratch.resize(n * st * 2);
    uint8_t *src = s_scratch.data();
    for (size_t i = 0; i < n; ++i)
      BuildVertex(rc, v[i], src + i * st);
    uint8_t *out = BatchReserve(outn);
    const auto put = [&](size_t i) {
      std::memcpy(out, src + i * st, st);
      out += st;
    };
    switch (cmd.prim_type) {
    case 0x80:
      for (size_t i = 0; i + 3 < n; i += 4) {
        put(i); put(i + 1); put(i + 2);
        put(i + 2); put(i + 3); put(i);
      }
      break;
    case 0x98:
      for (size_t i = 2; i < n; i++) {
        if (i & 1) { put(i - 1); put(i - 2); put(i); }
        else { put(i - 2); put(i - 1); put(i); }
      }
      break;
    case 0xA0:
      for (size_t i = 2; i < n; i++) { put(0); put(i - 1); put(i); }
      break;
    }
    BatchCommit(outn);
    return;
  }

  size_t outn = 0;
  if (cmd.prim_type == 0x90)
    outn = (n / 3) * 3;
  else if (cmd.prim_type == 0x80)
    outn = (n / 4) * 6;
  else if (cmd.prim_type == 0x98 || cmd.prim_type == 0xA0)
    outn = n >= 3 ? (n - 2) * 3 : 0;

  if (outn == 0)
    return;

  if (s_batch_verts + n > 65535)
    FlushBatch();

  const uint16_t b = static_cast<uint16_t>(s_batch_verts);

  uint8_t *out = BatchReserve(n);
  if (valid_pack) {
    std::memcpy(out, g_pack->bytes.data() + off, n * st);
  } else {
    for (size_t i = 0; i < n; ++i)
      BuildVertex(rc, v[i], out + i * st);
  }

  if (s_batch_idx.size() < s_batch_nidx + outn)
    s_batch_idx.resize(std::max<size_t>(s_batch_idx.size() * 2, s_batch_nidx + outn));

  uint16_t *idx_ptr = s_batch_idx.data() + s_batch_nidx;
  switch (cmd.prim_type) {
  case 0x90:
    for (size_t i = 0; i < outn; ++i)
      *idx_ptr++ = static_cast<uint16_t>(b + i);
    break;
  case 0x80:
    for (size_t i = 0; i + 3 < n; i += 4) {
      *idx_ptr++ = static_cast<uint16_t>(b + i);
      *idx_ptr++ = static_cast<uint16_t>(b + i + 1);
      *idx_ptr++ = static_cast<uint16_t>(b + i + 2);
      *idx_ptr++ = static_cast<uint16_t>(b + i + 2);
      *idx_ptr++ = static_cast<uint16_t>(b + i + 3);
      *idx_ptr++ = static_cast<uint16_t>(b + i);
    }
    break;
  case 0x98:
    for (size_t i = 2; i < n; ++i) {
      if (i & 1) {
        *idx_ptr++ = static_cast<uint16_t>(b + i - 1);
        *idx_ptr++ = static_cast<uint16_t>(b + i - 2);
        *idx_ptr++ = static_cast<uint16_t>(b + i);
      } else {
        *idx_ptr++ = static_cast<uint16_t>(b + i - 2);
        *idx_ptr++ = static_cast<uint16_t>(b + i - 1);
        *idx_ptr++ = static_cast<uint16_t>(b + i);
      }
    }
    break;
  case 0xA0:
    for (size_t i = 2; i < n; ++i) {
      *idx_ptr++ = static_cast<uint16_t>(b + 0);
      *idx_ptr++ = static_cast<uint16_t>(b + i - 1);
      *idx_ptr++ = static_cast<uint16_t>(b + i);
    }
    break;
  }
  BatchCommit(n);
  s_batch_nidx += outn;
}

static GLuint display_copy_fbo = 0;
static bool display_copy_ready = false;
// NWII_AUTODUMP: this Render()'s draws so far, per 2P viewport, printed with [FLASH].
static uint32_t s_fr_top = 0, s_fr_bot = 0, s_fr_other = 0, s_fr_undecoded = 0, s_fr_disp = 0;

void SetDisplayCopyFramebuffer(GLuint fbo) {
  display_copy_fbo = fbo;
  display_copy_ready = false;
}

GLuint GetDisplayCopyFramebuffer() {
  return display_copy_ready ? display_copy_fbo : 0;
}

class RendererGL : public IRenderer {
public:
  RendererGL() = default;
  ~RendererGL() override = default;

  void Initialize(void *window) override { m_window = window; }

  void Render(const std::vector<GXCommand> &commands) override {
    // NWII_HITCHLOG=1: closes the previous frame's counters ([HITCH] line
    // when it took over 50 ms); this frame's Render() time is added on exit.
    nwii::hitch::frame_boundary(commands.size());
    nwii::hitch::Scope hitch_render(nwii::hitch::g.render_us);

    glDepthMask(GL_TRUE);
    GLC_CLEAR(GL_DEPTH_BUFFER_BIT);
    s_fr_top = s_fr_bot = s_fr_other = s_fr_undecoded = s_fr_disp = 0;
    {
      // NWII_HITCH: frames that took over 40 ms (start to start), with what
      // the previous frame did: shader compiles, texture decodes, draws.
      static const bool hitch = NWII_GETENV("NWII_HITCH") != nullptr;
      if (hitch) {
        static auto last = std::chrono::steady_clock::now();
        static uint32_t last_dec = 0, nframe = 0;
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - last).count();
        ++nframe;
        if (ms > 40.0)
          printf("[HITCH] t=%.2f frame=%u ms=%.1f compiles=%d texdec=%u cmds=%zu\n",
                 std::chrono::duration<double>(now.time_since_epoch()).count(), nframe, ms,
                 s_compiles_this_frame, nwii::runtime::hle::g_tex_decodes - last_dec, commands.size());
        last = now; last_dec = nwii::runtime::hle::g_tex_decodes;
      }
    }
    s_compiles_this_frame = 0; // reset the per-frame shader compile budget
    nwii::glc::frame_end();  // NWII_GLC=1: GL calls per frame every 5 s
    ShaderCacheInit();
    {
      static const int warm = NWII_GETENV("NWII_SHADERWARM") ? std::atoi(NWII_GETENV("NWII_SHADERWARM")) : 0;
      if (warm > 0) {
        int made = 0;
        for (auto it = s_shader_bin.begin(); it != s_shader_bin.end() && made < warm; ++it) {
          if (s_shader_cache.count(it->first)) continue;
          const uint64_t h = it->first;
          if (GLuint p = ShaderFromCache(h)) {
            GLShader w = {};
            w.id = p;
            InitShaderUniforms(w);
            s_shader_cache[h] = w;
            ++made;
          }
          break;  // ShaderFromCache may erase: restart next frame
        }
      }
    }
    nwii::runtime::hle::TextureCache::get().begin_frame();
    {
      static bool s_ext_logged = false;  // once: what the driver offers
      if (!s_ext_logged) {
        s_ext_logged = true;
        printf("[GL] renderer=%s version=%s\n[GL] extensions=%s\n",
               (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION),
               (const char *)glGetString(GL_EXTENSIONS));
      }
    }
    // NWII_PASSLOG=1 (diagnostic): one frame in 300, the order of draws,
    // EFB copies (source rect, size, clear bit), display copies and the
    // EFB format, to see where the render pass breaks.
    static const bool s_passlog = NWII_GETENV("NWII_PASSLOG") != nullptr;
    // NWII_PASSLOG=a-b: every frame in [a, b]; otherwise one frame in 300.
    static const long s_pl_a = s_passlog ? std::strtol(NWII_GETENV("NWII_PASSLOG"), nullptr, 10) : 0;
    static const long s_pl_b = [] {
      const char *e = NWII_GETENV("NWII_PASSLOG");
      const char *d = e ? std::strchr(e, '-') : nullptr;
      return d ? std::strtol(d + 1, nullptr, 10) : -1L;
    }();
    const bool ptrace = s_passlog && (s_pl_b >= 0 ? ((long)g_stat_frames >= s_pl_a &&
                                                     (long)g_stat_frames <= s_pl_b)
                                                  : g_stat_frames % 300 == 150);
    int pdraws = 0;
    std::string plog;
    std::vector<uint32_t> pdests;  // copy destinations seen this frame
    static std::vector<uint32_t> s_pdests_prev;  // ... and in the previous frame
    auto pflush = [&] {
      if (pdraws) { plog += " D" + std::to_string(pdraws); pdraws = 0; }
    };
    if (g_state.pe_clear_pending) {
      g_state.pe_clear_pending = false;
      unsigned char cc[4];
      ::GX_GetClearColor(cc);
      glClearColor(cc[0] / 255.f, cc[1] / 255.f, cc[2] / 255.f, cc[3] / 255.f);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      GLC_CLEAR(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
      ApplyBlend();
      s_efb_enc = s_efb_want;  // every pixel replaced: nothing left to convert
      s_has_alt = false;
    }

    int reint_seen = s_reint_n;
    for (const auto &cmd : commands) {
      if (ptrace && s_reint_n != reint_seen) {
        reint_seen = s_reint_n;
        pflush();
        plog += " R" + std::to_string(s_efb_enc);
      }

      if (cmd.type != GXCommandType::DrawPrimitive && s_batch_open &&
          CommandNeedsFlush(cmd)) {
        if (NWII_GETENV("NWII_DRAWSTAT"))
          ++s_ds_reason[(uint32_t)cmd.type << 16 | (cmd.reg & 0xFFFF)];
        FlushBatch();
        s_batch_open = false;
      }
      if (cmd.type == GXCommandType::XFRegister) {
        int addr = cmd.reg;
        bool touched_proj = false;
        for (size_t i = 0; i < cmd.payload.size(); ++i) {
          int current_addr = addr + (int)i;
          if (current_addr >= 0x1000 && current_addr < 0x1000 + 256) {
            std::memcpy(&g_state.xf[current_addr - 0x1000], &cmd.payload[i], 4);
          }
          if (current_addr >= 0x0000 && current_addr <= 0x00FF) {
            g_state.posMatrices[current_addr] = cmd.payload[i];
            s_pos_rows_loaded |= 1ull << (current_addr / 4);
          } else if (current_addr >= 0x0400 && current_addr <= 0x045F) {
            g_state.normalMatrices[current_addr - 0x0400] = cmd.payload[i];
          } else if (current_addr >= 0x0500 && current_addr <= 0x05FF) {
            g_state.postMatrices[current_addr - 0x0500] = cmd.payload[i];
            s_post_rows_loaded |= 1ull << ((current_addr - 0x0500) / 4);
          } else if (current_addr >= 0x0600 && current_addr <= 0x067F) {
            int li = (current_addr - 0x0600) / 16;
            g_state.lights[li][(current_addr - 0x0600) % 16] = cmd.payload[i];
          } else if (current_addr >= 0x1020 && current_addr <= 0x1026) {
            g_state.projection[current_addr - 0x1020] = cmd.payload[i];
            if (current_addr == 0x1026) {
              std::memcpy(&g_state.projType, &cmd.payload[i], 4);
            }
            touched_proj = true;
          }
        }
        if (touched_proj) {
          g_state.projSet = true;
          ApplyProjection(s_active_shader.uProjMtx);
        }
      } else if (cmd.type == GXCommandType::BPRegister) {
        const uint32_t old_fmt = g_state.bp[0x43] & 7;
        ApplyBPRegister((uint8_t)cmd.reg, cmd.val);
        s_rbp[(uint8_t)cmd.reg] = cmd.val;
        s_rbp_known[(uint8_t)cmd.reg] = true;
        if (cmd.reg == 0x43 && (g_state.bp[0x43] & 7) != old_fmt) {
          NoteEfbFormatChange(old_fmt, g_state.bp[0x43] & 7);
          if (ptrace) {
            pflush();
            plog += " F" + std::to_string(g_state.bp[0x43] & 7);
          }
        }
        if (cmd.reg == 0x40) {
          ApplyZMode();
        }
        // EFB copy WITHOUT bit14 = copy to a texture in guest RAM. Grab the
        // just-rendered pixels into a GL texture keyed by the destination
        // address; texture lookups on that address sample it directly
        // (render-to-texture: title backgrounds, portraits, effects).
        if (cmd.reg == 0x52)
          // copies and the copy clear read/write the EFB (display copy: all of it)
          if (cmd.val & 0x4000)
            MaterializeEfbFormat(0, 0, 640, 528);
          else
            MaterializeEfbFormat(g_state.efbSrcX, g_state.efbSrcY, g_state.efbW, g_state.efbH);
        if (s_passlog && cmd.reg == 0x52 && !(cmd.val & 0x4000))
          pdests.push_back(g_state.efbCopyDest);
        if (ptrace && cmd.reg == 0x52) {
          pflush();
          char b[96];
          std::snprintf(b, sizeof b, " [%s %u,%u %ux%u%s%s fmt%u]",
                        (cmd.val & 0x4000) ? "DISP" : "COPY", g_state.efbSrcX, g_state.efbSrcY,
                        g_state.efbW, g_state.efbH, (cmd.val & 0x800) ? " clr" : "",
                        (cmd.val & 0x200) ? " half" : "", g_state.bp[0x43] & 7);
          plog += b;
          if (!(cmd.val & 0x4000)) {
            char d[16];
            std::snprintf(d, sizeof d, "->%X", g_state.efbCopyDest);
            plog.insert(plog.size() - 1, d);
          }
        }
        if (cmd.reg == 0x52 && (cmd.val & 0x4000) && display_copy_fbo) {
          ++nwii::glc::g.dispcopy;
          ++s_fr_disp;
          GLint draw_fbo = 0, read_fbo = 0;
          glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
          glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
          GLC_BINDFB(GL_READ_FRAMEBUFFER, draw_fbo);
          GLC_BINDFB(GL_DRAW_FRAMEBUFFER, display_copy_fbo);
          // Copy only the rectangle the game sends to the XFB (Mario Kart
          // Wii renders 608x456) and stretch it over the whole display
          // copy, as VI scales the XFB to the screen; copying a fixed
          // 640x480 left a black band on the right and bottom.
          GLint sx = g_state.efbSrcX, sw = g_state.efbW, sh = g_state.efbH;
          if (sw <= 0 || sh <= 0 || sx + sw > 640 || g_state.efbSrcY + sh > kEfbHeight) {
            sx = 0;
            sw = 640;
            sh = 480;
          }
          const GLint src_y = sw == 640 && sh == 480 && g_state.efbSrcY + sh > kEfbHeight ? 0 : g_state.efbSrcY;
          const int S = nwii_efb_scale();
          const GLint sy = kEfbHeight - (src_y + sh);
          s_disp_sx = sx; s_disp_sy = src_y; s_disp_sw = sw; s_disp_sh = sh;
          const GLboolean scissor_on = glIsEnabled(GL_SCISSOR_TEST);
          glDisable(GL_SCISSOR_TEST);
          glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
          GLC_BLITFB(sx * S, sy * S, (sx + sw) * S, (sy + sh) * S, 0, 0, 640 * S, 480 * S,
                            GL_COLOR_BUFFER_BIT,
                            sw == 640 && sh == 480 ? GL_NEAREST : GL_LINEAR);
          ApplyBlend();
          if (scissor_on)
            glEnable(GL_SCISSOR_TEST);
          GLC_BINDFB(GL_DRAW_FRAMEBUFFER, draw_fbo);
          GLC_BINDFB(GL_READ_FRAMEBUFFER, read_fbo);
          display_copy_ready = true;
          // NWII_SHOTFRAMES=<first>-<last>:<step>: save every step-th display copy in
          // that frame range, half size (files/shot_<frame>_<n>.tga), to catch
          // short glitches (2P views swapping at the race start).
          static const struct { long a, b, k; } s_shots = [] {
            long a = 0, b = -1, k = 1;
            if (const char *e = NWII_GETENV("NWII_SHOTFRAMES"))
              if (std::sscanf(e, "%ld-%ld:%ld", &a, &b, &k) < 2) b = -1;
            return decltype(s_shots){a, b, k < 1 ? 1 : k};
          }();
          if ((long)g_stat_frames >= s_shots.a && (long)g_stat_frames <= s_shots.b &&
              ((long)g_stat_frames - s_shots.a) % s_shots.k == 0) {
            static int s_shot_n = 0;
            const int W = 640 * S, H = 480 * S;
            std::vector<unsigned char> px((size_t)W * H * 4);
            GLC_BINDFB(GL_READ_FRAMEBUFFER, display_copy_fbo);
            glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            GLC_BINDFB(GL_READ_FRAMEBUFFER, read_fbo);
            static const std::string s_dir =
                std::filesystem::path(nwii::runtime::Config::get().game_dir).parent_path().string();
            char name[512];
            std::snprintf(name, sizeof(name), "%s/shot_%05llu_%03d.tga", s_dir.c_str(),
                          (unsigned long long)g_stat_frames, s_shot_n++);
            if (std::FILE *f = std::fopen(name, "wb")) {
              const int w2 = 320, h2 = 240;
              const unsigned char hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                             (unsigned char)(w2 & 0xFF), (unsigned char)(w2 >> 8),
                                             (unsigned char)(h2 & 0xFF), (unsigned char)(h2 >> 8), 24, 0};
              std::fwrite(hdr, 1, 18, f);
              std::vector<unsigned char> row((size_t)w2 * 3);
              for (int y = 0; y < h2; ++y) {
                for (int x = 0; x < w2; ++x) {
                  const unsigned char *q = &px[((size_t)(y * H / h2) * W + x * W / w2) * 4];
                  row[x * 3] = q[2]; row[x * 3 + 1] = q[1]; row[x * 3 + 2] = q[0];
                }
                std::fwrite(row.data(), 1, row.size(), f);
              }
              std::fclose(f);
            }
          }
          // NWII_AUTODUMP=1: when the displayed frame suddenly goes dark
          // (race black flashes), dump the next frame(s) as dumpnow does.
          static const bool s_autodump = NWII_GETENV("NWII_AUTODUMP") != nullptr;
          if (s_autodump) {
            // Per half (2P split screen): 8 samples each; a flash may hit
            // only one viewport.
            static float s_prev[2] = {-1.0f, -1.0f};
            static int s_autodumps = 0;
            GLC_BINDFB(GL_READ_FRAMEBUFFER, display_copy_fbo);
            float lum[2] = {0.0f, 0.0f};
            for (int half = 0; half < 2; ++half)
              for (int gy = 0; gy < 2; ++gy)
                for (int gx = 0; gx < 4; ++gx) {
                  unsigned char c[4] = {0};
                  // display copy rows: GL y 0 = bottom of the screen
                  const int y = (half == 0 ? 300 : 60) + gy * 120;
                  glReadPixels((80 + gx * 160) * S, y * S, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
                  lum[half] += (c[0] + c[1] + c[2]) / 3.0f / 8.0f;
                }
            const bool split = g_stat_frames > 300 && g_stat_frames - s_last_split_copy < 30;
            // Save the flagged display copy and the one after it
            // (files/flash<k>_<frame>.tga, at most 16) to see what was shown.
            static int s_flash_save = 0, s_flash_tgas = 0;
            bool flagged = false;
            for (int half = 0; half < 2; ++half)
              if (split && s_prev[half] > 40.0f && lum[half] < s_prev[half] * 0.35f) flagged = true;
            if ((flagged || s_flash_save > 0) && s_flash_tgas < 16) {
              s_flash_save = flagged ? 1 : 0;
              const int W = 640 * S, H = 480 * S;
              std::vector<unsigned char> px((size_t)W * H * 4);
              glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
              static const std::string s_dir =
                  std::filesystem::path(nwii::runtime::Config::get().game_dir).parent_path().string();
              char name[512];
              std::snprintf(name, sizeof(name), "%s/flash%02d_%llu.tga", s_dir.c_str(), s_flash_tgas++,
                            (unsigned long long)g_stat_frames);
              if (std::FILE *f = std::fopen(name, "wb")) {
                const unsigned char hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                               (unsigned char)(W & 0xFF), (unsigned char)(W >> 8),
                                               (unsigned char)(H & 0xFF), (unsigned char)(H >> 8), 24, 0};
                std::fwrite(hdr, 1, 18, f);
                std::vector<unsigned char> row((size_t)W * 3);
                for (int y = 0; y < H; ++y) {
                  for (int x = 0; x < W; ++x) {
                    const unsigned char *q = &px[((size_t)y * W + x) * 4];
                    row[x * 3] = q[2]; row[x * 3 + 1] = q[1]; row[x * 3 + 2] = q[0];
                  }
                  std::fwrite(row.data(), 1, row.size(), f);
                }
                std::fclose(f);
              }
            }
            for (int half = 0; half < 2; ++half) {
              if (split && s_prev[half] > 40.0f && lum[half] < s_prev[half] * 0.35f) {
                printf("[FLASH] frame=%llu half=%s lum %.1f->%.1f draws top=%u bot=%u other=%u "
                       "undecoded=%u disp#%u cmds=%zu\n",
                       (unsigned long long)g_stat_frames, half == 0 ? "top" : "bottom",
                       s_prev[half], lum[half], s_fr_top, s_fr_bot, s_fr_other, s_fr_undecoded,
                       s_fr_disp, commands.size());
                if (s_autodumps < 10 && !s_dump_request) {
                  ++s_autodumps;
                  s_dump_request = true;
                }
              }
              s_prev[half] = lum[half];
            }
            GLC_BINDFB(GL_READ_FRAMEBUFFER, read_fbo);
          }
        }
        if (cmd.reg == 0x52 && !(cmd.val & 0x4000)) {
          uint32_t dest = g_state.efbCopyDest;
          uint32_t w = g_state.efbW, h = g_state.efbH;
          static const bool s_copylog = NWII_GETENV("NWII_COPYLOG") != nullptr;
          if (w == 608 && h == 228) s_last_split_copy = g_stat_frames;
          // NWII_DUMPONCOPY=<hex dest>: dump the next frame(s) the first
          // time a texture copy to that address is seen (e.g. 00FD73E0, the
          // 2P select screen's P1 preview).
          static const uint32_t s_dumponcopy = [] {
            const char *e = NWII_GETENV("NWII_DUMPONCOPY");
            return e ? (uint32_t)std::strtoul(e, nullptr, 16) : 0u;
          }();
          static bool s_dumponcopy_done = false;
          if (s_dumponcopy && dest == s_dumponcopy && !s_dumponcopy_done) {
            s_dumponcopy_done = true;
            s_dump_request = true;
            printf("[DUMPONCOPY] %08X seen at frame %llu\n", dest, (unsigned long long)g_stat_frames);
          }
          if (s_copylog) {
            static int n = 0;
            if ((w != 128 && w != 32) ? n++ < 400 : n < 60 && n++ >= 0)
              printf("[EFBCOPY] dest=%08X src=%u,%u %ux%u ctrl=%06X frame=%llu\n", dest,
                     g_state.efbSrcX, g_state.efbSrcY, w, h, cmd.val,
                     (unsigned long long)g_stat_frames);
            static int face_copies = 0;
            if (w == 192) s_face_copied = true;
            if ((w == 192 || w == 32) && face_copies++ < 3)
              for (const auto &l : s_copylog_lines)
                printf("%s\n", l.c_str());
            s_copylog_lines.clear();
          }
          // NWII_NOEFBCOPY=1 (diagnostic): skip EFB-to-texture copies, to
          // measure what the render-pass breaks they cause cost on a tiler.
          static const bool s_noefbcopy = NWII_GETENV("NWII_NOEFBCOPY") != nullptr;
          if (!s_noefbcopy && dest && w > 0 && h > 0 && w <= 1024 && h <= 1024) {
            GLuint tex =
                nwii::runtime::hle::TextureCache::get().find_efb_texture(dest);
            if (!tex)
              glGenTextures(1, &tex);
            // Copy through a blit: the source rectangle is given from the top
            // of the EFB, and texture row 0 must be the top row, as in the
            // textures the game uploads. Bit 9 halves the size (box filter).
            const bool half = (cmd.val & 0x200) != 0;
            const GLsizei tw = half ? (GLsizei)std::max(1u, w / 2) : (GLsizei)w;
            const GLsizei th = half ? (GLsizei)std::max(1u, h / 2) : (GLsizei)h;
            glBindTexture(GL_TEXTURE_2D, tex);
            // Storage is (re)specified only when the size changes. Doing it
            // on every copy made the Mali driver keep the old storage alive
            // while queued draws still sampled it: memory that grew with
            // every copy the race intro makes (several per frame).
            static std::unordered_map<GLuint, uint32_t> s_efb_tex_size;
            const uint32_t sz_key = (uint32_t)tw << 16 | (uint32_t)th;
            auto sz_it = s_efb_tex_size.find(tex);
            if (sz_it == s_efb_tex_size.end() || sz_it->second != sz_key) {
              GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA,
                           GL_UNSIGNED_BYTE, nullptr);
              s_efb_tex_size[tex] = sz_key;
            }
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            static GLuint copy_fbo = 0;
            if (!copy_fbo)
              glGenFramebuffers(1, &copy_fbo);
            ++nwii::glc::g.efbcopy;
            GLint efb_fbo = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &efb_fbo);
            GLC_BINDFB(GL_DRAW_FRAMEBUFFER, copy_fbo);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, tex, 0);
            GLC_BINDFB(GL_READ_FRAMEBUFFER, efb_fbo);
            const int S = nwii_efb_scale();
            const GLint sx0 = g_state.efbSrcX * S;
            const GLint sy0 = (kEfbHeight - (GLint)(g_state.efbSrcY + h)) * S;
            const GLint sw = (GLint)w * S, sh = (GLint)h * S;
#ifndef __ANDROID__
            if (s_copylog && w <= 192) {
              // Diagnostics: depth range and opaque pixels of the source.
              std::vector<float> dz((size_t)w * h);
              glReadPixels(sx0, sy0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, dz.data());
              std::vector<unsigned char> cz((size_t)w * h * 4);
              glReadPixels(sx0, sy0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, cz.data());
              float mn = 2, mx = -1;
              size_t lit = 0;
              for (size_t i = 0; i < dz.size(); ++i) {
                mn = std::min(mn, dz[i]);
                mx = std::max(mx, dz[i]);
                if (cz[i * 4] | cz[i * 4 + 1] | cz[i * 4 + 2] | cz[i * 4 + 3]) ++lit;
              }
              printf("[EFBCOPY] source depth %.4f..%.4f, %zu non-zero pixels\n", mn, mx, lit);
            }
#endif
            const uint32_t pixfmt = g_state.bp[0x43] & 7;
            int conv = EfbCopyMode(cmd.val, pixfmt == 3);
            // Formats without alpha copy it as fully opaque.
            if (conv < 0 && (pixfmt == 0 || pixfmt == 2))
              conv = 6;
            if (conv >= 0) {
              EfbCopyConvert(tex, tw, th, sx0, sy0, sw, sh, conv,
                             pixfmt == 0 || pixfmt == 2, efb_fbo, copy_fbo);
              GLC_BINDFB(GL_DRAW_FRAMEBUFFER, copy_fbo);
              GLC_BINDFB(GL_READ_FRAMEBUFFER, efb_fbo);
            } else {
              const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
              glDisable(GL_SCISSOR_TEST);
              glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
              GLC_BLITFB(sx0, sy0, sx0 + sw, sy0 + sh, 0, th,
                                tw, 0, GL_COLOR_BUFFER_BIT,
                                half || S > 1 ? GL_LINEAR : GL_NEAREST);
              ApplyBlend();
              if (scissor)
                glEnable(GL_SCISSOR_TEST);
            }
            static const long s_dump_frame_c = [] {
              const char *e = NWII_GETENV("NWII_DUMPFRAME");
              return e ? std::strtol(e, nullptr, 10) : -1L;
            }();
            const bool dump_this = InDumpFrames(s_dump_frame_c);
            if (dump_this) {
              unsigned char ccl[4];
              ::GX_GetClearColor(ccl);
              printf("[COPY] dest=%08X src=%u,%u %ux%u ctrl=%06X pixfmt=%u clear=%02X%02X%02X%02X cm=%06X "
                     "zmode=%06X zu=%d zclear=%06X fbo=%d\n",
                     dest, g_state.efbSrcX, g_state.efbSrcY, w, h, cmd.val, g_state.bp[0x43] & 7,
                     ccl[0], ccl[1], ccl[2], ccl[3], g_state.bp[0x41], g_state.bp[0x40],
                     (int)g_state.zMode.update, g_state.bp[0x51] & 0xFFFFFF, efb_fbo);
              // Whole EFB before this copy (RGB + alpha side by side).
              static int full_seq = 0;
              std::vector<unsigned char> px(640 * 528 * 4);
              GLC_BINDFB(GL_READ_FRAMEBUFFER, efb_fbo);
              glReadPixels(0, 0, 640, 528, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
              char nm[64];
              std::snprintf(nm, sizeof(nm), "efbfull_%02d.tga", full_seq++);
              if (std::FILE *f = std::fopen(nm, "wb")) {
                const unsigned char hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                               (unsigned char)(1280 & 0xFF), (unsigned char)(1280 >> 8),
                                               (unsigned char)(528 & 0xFF), (unsigned char)(528 >> 8),
                                               24, 0};
                std::fwrite(hdr, 1, 18, f);
                for (int y = 0; y < 528; ++y) {
                  for (int x = 0; x < 640; ++x) {
                    const unsigned char *p = &px[(y * 640 + x) * 4];
                    const unsigned char bgr[3] = {p[2], p[1], p[0]};
                    std::fwrite(bgr, 1, 3, f);
                  }
                  for (int x = 0; x < 640; ++x) {
                    const unsigned char a = px[(y * 640 + x) * 4 + 3];
                    const unsigned char bgr[3] = {a, a, a};
                    std::fwrite(bgr, 1, 3, f);
                  }
                }
                std::fclose(f);
              }
            }
            static int s_copy_dumps = 0;
            if ((s_copylog && (w == 192 || w == 32 || w == 128) && s_copy_dumps++ < 120) || dump_this) {
              // Diagnostics: save the copied texture (RGBA, top row first).
              std::vector<unsigned char> px((size_t)tw * th * 4);
              GLC_BINDFB(GL_READ_FRAMEBUFFER, copy_fbo);
              glReadPixels(0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
              // Next to shadercache.bin: the process cwd is not writable on Android.
              static const std::string s_dump_dir =
                  std::filesystem::path(nwii::runtime::Config::get().game_dir).parent_path().string();
              char name[512];
              static int copy_seq = 0;
              std::snprintf(name, sizeof(name), "%s/d%d_efbcopy_%02d_%08X.tga", s_dump_dir.c_str(),
                            s_dump_id, copy_seq++, dest);
              if (std::FILE *f = std::fopen(name, "wb")) {
                const unsigned char hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                               (unsigned char)(tw & 0xFF), (unsigned char)(tw >> 8),
                                               (unsigned char)(th & 0xFF), (unsigned char)(th >> 8),
                                               32, 8};
                std::fwrite(hdr, 1, 18, f);
                for (size_t i = 0; i < (size_t)tw * th; ++i) {
                  const unsigned char bgra[4] = {px[i * 4 + 2], px[i * 4 + 1], px[i * 4], px[i * 4 + 3]};
                  std::fwrite(bgra, 1, 4, f);
                }
                std::fclose(f);
              }
            }
            GLC_BINDFB(GL_FRAMEBUFFER, efb_fbo);
            nwii::runtime::hle::TextureCache::get().register_efb_texture(dest,
                                                                         tex);
            if (cmd.val & 0x800) {
              unsigned char cc[4];
              ::GX_GetClearColor(cc);
              glClearColor(cc[0] / 255.f, cc[1] / 255.f, cc[2] / 255.f,
                           cc[3] / 255.f);
              // As on the console (and Dolphin), the clear honours the PE
              // colour/alpha/depth update flags: effects clear only alpha or
              // only depth of a scratch area and keep the rest.
              const uint32_t cm0 = g_state.bp[0x41];
              const GLboolean cu = (cm0 >> 3) & 1 ? GL_TRUE : GL_FALSE;
              const GLboolean au = ((cm0 >> 4) & 1) && (g_state.bp[0x43] & 7) == 1
                                       ? GL_TRUE : GL_FALSE;
              // NWII_COPYCLEARZ=1 (diagnostic): copy clears always clear depth.
              static const bool s_forcez = NWII_GETENV("NWII_COPYCLEARZ") != nullptr;
              // Z update as the hardware sees it at the copy: the raw BP 0x40
              // this loop applied (and the register mirror), not only the
              // decoded zMode, which was seen out of step on the 2P select
              // screen (P2 preview drawn against P1's depth).
              const bool raw_zu = ((g_state.bp[0x40] >> 4) & 1) ||
                                  (s_rbp_known[0x40] && ((s_rbp[0x40] >> 4) & 1));
              if (raw_zu != g_state.zMode.update && NWII_GETENV("NWII_ZCLEARLOG")) {
                static int nd = 0;
                if (nd++ < 40)
                  printf("[ZCLEAR] desync zMode.update=%d bp40=%06X rbp40=%06X dest=%08X\n",
                         (int)g_state.zMode.update, g_state.bp[0x40], s_rbp[0x40], dest);
              }
              // A copy clear that clears colour also resets depth in the
              // copied rect. MKWii's 2P select screen renders both character
              // previews into the same EFB rect (176,100 256x256) with only a
              // copy-with-clear in between, zmode update OFF at the copy, and
              // nothing else touching that rect; without this, player 2's
              // preview is depth-tested against player 1's. Race bloom copies
              // (colour/alpha update off) are not affected.
              // NWII_NOCOPYZHEUR=1 restores the strict zmode-update rule.
              static const bool s_nozheur = NWII_GETENV("NWII_NOCOPYZHEUR") != nullptr;
              const bool heur_z = !s_nozheur && cu;
              const bool zu = g_state.zMode.update || raw_zu || s_forcez || heur_z;
              // The clear covers only the copied rectangle, as on the
              // console: clearing the whole EFB after a scratch copy wiped
              // what the frame had drawn so far.
              glEnable(GL_SCISSOR_TEST);
              glScissor(sx0, sy0, (GLsizei)sw, (GLsizei)sh);
              glColorMask(cu, cu, cu, au);
              glDepthMask(zu ? GL_TRUE : GL_FALSE);
              GLbitfield bits = 0;
              if (cu || au) bits |= GL_COLOR_BUFFER_BIT;
              static const bool s_zclearlog = NWII_GETENV("NWII_ZCLEARLOG") != nullptr;
              if (s_zclearlog && (g_state.bp[0x51] & 0xFFFFFF) != 0xFFFFFF) {
                static int n = 0;
                if (n++ < 60)
                  printf("[ZCLEAR] z=%06X zu=%d cu=%d au=%d rect=%d,%d %ux%u dest=%08X zmode=%06X frame=%llu\n",
                         g_state.bp[0x51] & 0xFFFFFF, (int)zu, (int)cu, (int)au, sx0, sy0, w, h, dest,
                         g_state.bp[0x40], (unsigned long long)g_stat_frames);
              }
              if (zu) {
                bits |= GL_DEPTH_BUFFER_BIT;
                // GX clears depth to the 24-bit value of BP 0x51, not
                // always to the far plane.
#ifdef __ANDROID__
                glClearDepthf((g_state.bp[0x51] & 0xFFFFFF) / 16777215.0f);
#else
                glClearDepth((g_state.bp[0x51] & 0xFFFFFF) / 16777215.0);
#endif
              }
              if (bits) GLC_CLEAR(bits);
              if (dump_this)
                printf("[COPYCLEAR] bits=%X zu=%d cu=%d au=%d rect=%d,%d %dx%d\n", bits, (int)zu,
                       (int)cu, (int)au, sx0, sy0, sw, sh);
#ifdef __ANDROID__
              glClearDepthf(1.0f);  // the frame clears elsewhere expect the far plane
#else
              glClearDepth(1.0);
#endif
              ApplyScissor();
              ApplyZMode();
              ApplyBlend();
              g_state.pe_clear_pending = false;
            }
          }
        }
      } else if (cmd.type == GXCommandType::DrawPrimitive) {
        if (cmd.vertices.empty()) {
          ++s_fr_undecoded;
          continue; // not decoded (over the frame's vertex budget)
        }
        {
          float vy;
          std::memcpy(&vy, &g_state.xf[0x1A + 4], 4);
          if (vy == 456.0f) ++s_fr_top; else if (vy == 684.0f) ++s_fr_bot; else ++s_fr_other;
        }
        ++s_ds_draws;
        if (ptrace)
          ++pdraws;

        if (!s_batch_open) {
          int sx, sy, sw, sh;
          CurrentScissorRect(sx, sy, sw, sh);
          MaterializeEfbFormat(sx, sy, sw, sh);
        }
        if (!s_batch_open && g_ctx_ptr) {
          // Only the maps the shader samples: TEV stage orders and indirect
          // references (as tev_shader_gen reads them). Binding all 8 stages
          // with an address cost 3 GL calls and a cache lookup each per
          // batch (idea from Nemotron Super). NWII_BINDALL=1: old behaviour.
          static const bool s_bindall = NWII_GETENV("NWII_BINDALL") != nullptr;
          uint32_t used = s_bindall ? 0xFFu : 0u;
          std::memset(s_lod_bias, 0, sizeof(s_lod_bias));
          if (!s_bindall) {
            const int ntev = g_state.numTevStages ? g_state.numTevStages : 1;
            for (int t = 0; t < ntev && t < 16; ++t)
              if (g_state.tevStages[t].texMap < 8)
                used |= 1u << g_state.tevStages[t].texMap;
            const int nind = (int)((g_state.bp[0x00] >> 16) & 7);
            for (int j = 0; j < nind && j < 4; ++j)
              used |= 1u << ((g_state.bp[0x27] >> (6 * j)) & 7);
          }
          for (int i = 0; i < 8; ++i) {
            const auto &stage = g_state.texStages[i];
            if ((used >> i & 1) && stage.base_addr != 0 && stage.width > 0 && stage.height > 0) {
              // Select the unit first: get_texture binds a texture it creates
              // or refreshes to the active unit, which used to be the previous
              // stage's. Video frames (new Y/U/V textures every frame) then
              // ended up with U on the Y unit and V on the U unit.
              if (ptrace) {
                // Uses of copy destinations: this frame (U) or previous (P).
                const uint32_t a = stage.base_addr;
                const bool cur = std::find(pdests.begin(), pdests.end(), a) != pdests.end();
                const bool prev = std::find(s_pdests_prev.begin(), s_pdests_prev.end(), a) !=
                                  s_pdests_prev.end();
                if (ptrace && (cur || prev)) {
                  char u[24];
                  std::snprintf(u, sizeof u, " %s%X", cur ? "U" : "P", a);
                  if (plog.size() < strlen(u) || plog.compare(plog.size() - strlen(u), strlen(u), u)) {
                    pflush();
                    plog += u;
                  }
                }
              }
              glActiveTexture(GL_TEXTURE0 + i);
              GLuint tex = nwii::runtime::hle::TextureCache::get().get_texture(
                  *g_ctx_ptr, stage);
              // NWII_TEX1X1=1 (diagnostic): sample a 1x1 texture instead, to
              // measure the memory traffic of texture reads.
              static const bool s_tex1 = NWII_GETENV("NWII_TEX1X1") != nullptr;
              if (s_tex1) {
                static GLuint one = 0;
                if (!one) {
                  const uint32_t px = 0xFF808080u;
                  glGenTextures(1, &one);
                  glBindTexture(GL_TEXTURE_2D, one);
                  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &px);
                  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
                }
                tex = one;
              }
              glBindTexture(GL_TEXTURE_2D, tex);
              ApplySampler(i, stage, tex);
              s_lod_bias[i] = s_tex1 ? 0.0f : GxLodBias(stage, tex);
            }
          }
        }
        DrawPrimitive(cmd);
      }
    }
    if (s_batch_open) {
      FlushBatch();
      s_batch_open = false;
    }
    if (ptrace) {
      pflush();
      printf("[PASSLOG] frame=%llu%s\n", (unsigned long long)g_stat_frames, plog.c_str());
    }
    if (s_passlog)
      s_pdests_prev = pdests;
    // NWII_DRAWSTAT=1: GX draws vs GL draws and the batch breaks avoided,
    // every 5 s.
    static const bool s_drawstat = NWII_GETENV("NWII_DRAWSTAT") != nullptr;
    if (s_drawstat) {
      static auto t0 = std::chrono::steady_clock::now();
      const auto now = std::chrono::steady_clock::now();
      if (now - t0 >= std::chrono::seconds(5)) {
        t0 = now;
        printf("[DRAWSTAT] gx_draws=%llu gl_draws=%llu verts=%llu idx=%llu skipped: mtx=%llu xf_same=%llu bp_same=%llu\n",
               (unsigned long long)s_ds_draws, (unsigned long long)s_ds_gl_draws,
               (unsigned long long)s_ds_verts, (unsigned long long)s_ds_idx,
               (unsigned long long)s_ds_skip_mtx, (unsigned long long)s_ds_skip_xf,
               (unsigned long long)s_ds_skip_bp);
        printf("[DRAWSTAT] uniform uploads=%llu bytes=%llu gl_draws_after_upload=%llu\n",
               (unsigned long long)s_ds_unif, (unsigned long long)s_ds_unif_bytes,
               (unsigned long long)s_ds_unif_draws);
        s_ds_verts = s_ds_idx = 0;
        s_ds_unif = s_ds_unif_bytes = s_ds_unif_draws = 0;
        {
          std::vector<std::pair<uint64_t, uint32_t>> top;
          for (auto &e : s_ds_reason) top.emplace_back(e.second, e.first);
          std::sort(top.rbegin(), top.rend());
          printf("[DRAWSTAT] breaks:");
          for (size_t i = 0; i < top.size() && i < 14; ++i)
            printf(" %s%X=%llu", (top[i].second >> 16) == (uint32_t)GXCommandType::BPRegister ? "bp" :
                   (top[i].second >> 16) == (uint32_t)GXCommandType::XFRegister ? "xf" : "t",
                   top[i].second & 0xFFFF, (unsigned long long)top[i].first);
          printf("\n");
          s_ds_reason.clear();
        }
        s_ds_draws = s_ds_gl_draws = s_ds_skip_mtx = s_ds_skip_xf = s_ds_skip_bp = 0;
      }
    }
    // Leave GL as the presenter expects it: scissor also clips clears and
    // blits, and the viewport may point at a sub-rectangle.
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, ScaledEfbWidth(), ScaledEfbHeight());
  }

  void Present() override {}

private:
  void *m_window = nullptr;
};

std::unique_ptr<IRenderer> CreateRendererGL() {
  return std::make_unique<RendererGL>();
}

} // namespace nwii::runtime::gx

uint64_t nwii_stat_hash0() { return nwii::runtime::gx::g_stat_hash0; }
uint64_t nwii_stat_shaders() { return nwii::runtime::gx::g_stat_shaders; }

namespace nwii::runtime::gx {}
