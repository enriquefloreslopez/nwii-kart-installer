#include "runtime/thp_async.h"
#include "runtime/tex_snap.h"
#include <atomic>
#include "runtime/gl_counters.h"
#include <unordered_map>
#include "runtime/env.h"
#include <cstdio>
#include <cstdlib>
#include "runtime/texture_cache_gl.h"
#include <iostream>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include <unordered_set>
#include "runtime/config.h"
#include "runtime/hitch.h"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO_WARNINGS
#include "stb_image.h"

// GX texture decoding, kept bit-exact with Dolphin's TextureDecoder:




namespace nwii::runtime::hle {

using gx::g_state;

// Bytes of GL texture storage held by the cache (for the [GXMEM] line).
// The Mali GPU shares the tablet's 1.8 GB of RAM, so this is RAM.
std::atomic<size_t> g_tex_cache_bytes{0};
std::atomic<size_t> g_tex_cache_count{0};
uint32_t g_tex_decodes = 0;  // textures decoded (uploaded), for NWII_HITCH
static std::unordered_map<GLuint, uint32_t> s_tex_bytes;

// Mip levels uploaded past level 0 per GL texture (absent: none). The
// renderer only uses a mipmapping min filter on textures listed here, or
// sampling an incomplete texture would read black.
static std::unordered_map<GLuint, uint8_t> s_tex_levels;

int TextureCache::levels(GLuint tex) const {
    auto it = s_tex_levels.find(tex);
    return it == s_tex_levels.end() ? 0 : it->second;
}

static std::unordered_map<GLuint, uint8_t> s_tex_lodshift;
static size_t s_replaced_bytes = 0;  // GPU bytes of texture-pack replacements
int TextureCache::lod_shift(GLuint tex) const {
    auto it = s_tex_lodshift.find(tex);
    return it == s_tex_lodshift.end() ? 0 : it->second;
}

static void tex_account(GLuint tex, uint32_t bytes) {
    auto [it, fresh] = s_tex_bytes.try_emplace(tex, bytes);
    if (!fresh) {
        g_tex_cache_bytes -= it->second;
        it->second = bytes;
    }
    g_tex_cache_bytes += bytes;
}

TextureCache& TextureCache::get() {
    static TextureCache instance;
    return instance;
}

void TextureCache::clear() {
    nwii::hitch::add(nwii::hitch::g.texclears);
    for (auto& pair : cache) {
        glDeleteTextures(1, &pair.second);
        s_tex_levels.erase(pair.second);
        if (auto b = s_tex_bytes.find(pair.second); b != s_tex_bytes.end()) {
            g_tex_cache_bytes -= b->second;
            s_tex_bytes.erase(b);
        }
    }
    cache.clear();
    slots.clear();
    ++memo_gen;  // memo entries may name deleted textures
    // efb_textures deliberately survive: their GL objects are owned by the
    // renderer's copy path and re-filled every EFB copy.
}

void TextureCache::register_efb_texture(uint32_t addr, GLuint tex) {
    efb_textures[addr & 0x1FFFFFFF] = tex;
}

GLuint TextureCache::find_efb_texture(uint32_t addr) const {
    auto it = efb_textures.find(addr & 0x1FFFFFFF);
    return it == efb_textures.end() ? 0 : it->second;
}

// 5/6/4/3-bit channel expansion, matching Dolphin's ConvertNTo8 tables.
static inline uint8_t c5to8(uint32_t v) { return (uint8_t)((v << 3) | (v >> 2)); }
static inline uint8_t c6to8(uint32_t v) { return (uint8_t)((v << 2) | (v >> 4)); }
static inline uint8_t c4to8(uint32_t v) { return (uint8_t)((v << 4) | v); }
static inline uint8_t c3to8(uint32_t v) { return (uint8_t)((v << 5) | (v << 2) | (v >> 1)); }

uint32_t texture_data_size(uint32_t width, uint32_t height, uint32_t format) {
    uint32_t tw, th, bpp;
    switch ((TextureFormat)format) {
        case TextureFormat::I4:     tw = 8; th = 8; bpp = 4;  break;
        case TextureFormat::I8:     tw = 8; th = 4; bpp = 8;  break;
        case TextureFormat::IA4:    tw = 8; th = 4; bpp = 8;  break;
        case TextureFormat::IA8:    tw = 4; th = 4; bpp = 16; break;
        case TextureFormat::RGB565: tw = 4; th = 4; bpp = 16; break;
        case TextureFormat::RGB5A3: tw = 4; th = 4; bpp = 16; break;
        case TextureFormat::RGBA8:  tw = 4; th = 4; bpp = 32; break;
        case TextureFormat::C4:     tw = 8; th = 8; bpp = 4;  break;
        case TextureFormat::C8:     tw = 8; th = 4; bpp = 8;  break;
        case TextureFormat::C14X2:  tw = 4; th = 4; bpp = 16; break;
        case TextureFormat::CMPR:   tw = 8; th = 8; bpp = 4;  break;
        default:                    tw = 4; th = 4; bpp = 16; break;
    }
    uint32_t wt = (width + tw - 1) / tw;
    uint32_t ht = (height + th - 1) / th;
    return wt * ht * tw * th * bpp / 8;
}

// Texture pack: PNGs that replace game textures, at any resolution. A file
// named tex_<w>x<h>_<fmt>_<hash>.png replaces the texture whose raw GX data
// hashes (FNV-1a 64 over the whole texel data, see texpack_hash) to <hash>.
// Directory: NWII_TEXPACK, else <game_dir>/../textures.
uint64_t texpack_hash(const uint8_t* p, uint32_t size) {
    // FNV-1a over little-endian 64-bit words (tail bytes one at a time):
    // tools/texpack.py computes the same value from TPL files.
    uint64_t h = 14695981039346656037ull;
    uint32_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
    }
    for (; i < size; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

namespace {
struct TexPack {
    std::unordered_map<uint64_t, std::string> files;
    TexPack() {
        std::string dir;
        if (const char* env = NWII_GETENV("NWII_TEXPACK")) dir = env;
        else dir = (std::filesystem::path(Config::get().game_dir).parent_path() / "textures").string();
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
            const std::string name = e.path().filename().string();
            const auto us = name.rfind('_');
            const auto ext = e.path().extension();
            if (name.rfind("tex_", 0) != 0 || us == std::string::npos ||
                (ext != ".png" && ext != ".astc")) continue;
            // ASTC (compressed on the GPU, 4-9x smaller than RGBA8) wins
            // over a PNG of the same texture.
            auto& slot = files[std::strtoull(name.c_str() + us + 1, nullptr, 16)];
            if (slot.empty() || ext == ".astc") slot = e.path().string();
        }
        std::cout << "[TexPack] " << files.size() << " replacement textures in " << dir
                  << (ec ? " (" + ec.message() + ")" : std::string()) << std::endl;
    }
};
TexPack& texpack() { static TexPack p; return p; }

// NWII_TEXPACK_CHECK: the original texture, as decoded here, of each pack
// file used, to <pack dir>/../texcheck/<stem>.tga once per file, as ground
// truth for tools/texpack/verify.py. Written with Nemotron Super.
static void texpack_check(TextureCache& tc, CPUContext& ctx, const gx::TexStage& stage,
                          const std::string& pack_file) {
    static const bool on = NWII_GETENV("NWII_TEXPACK_CHECK") != nullptr;
    static std::unordered_set<std::string> done;
    if (!on || !done.insert(pack_file).second) return;
    const std::filesystem::path pp(pack_file);
    const auto dir = (pp.parent_path().parent_path() / "texcheck");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::FILE* f = std::fopen((dir / (pp.stem().string() + ".tga")).string().c_str(), "wb");
    if (!f) return;
    Image img = tc.decode_texture(ctx, stage);
    const uint32_t w = stage.width, h = stage.height;
    const unsigned char hdr[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                   (unsigned char)w, (unsigned char)(w >> 8),
                                   (unsigned char)h, (unsigned char)(h >> 8), 32, 0x28};
    std::fwrite(hdr, 1, 18, f);
    const Color* px = (const Color*)img.data;
    for (uint32_t i = 0; i < w * h; ++i) {
        const unsigned char bgra[4] = {px[i].b, px[i].g, px[i].r, px[i].a};
        std::fwrite(bgra, 1, 4, f);
    }
    std::fclose(f);
    UnloadImage(img);
}

// An astcenc .astc file (16-byte header, then 16-byte blocks) as a GL
// texture, or 0. GLES 3.2 has the 2D LDR block sizes in core.
// Reads an .astc file; false when missing or malformed. Fills the GL format.
static bool read_astc(const std::string& path, std::vector<uint8_t>& d, GLenum& fmt,
                      uint32_t& w, uint32_t& h, bool quiet);

GLuint load_astc(const std::string& path) {
    std::vector<uint8_t> d;
    GLenum fmt = 0;
    uint32_t w = 0, h = 0;
    if (!read_astc(path, d, fmt, w, h, false)) return 0;
    while (glGetError() != GL_NO_ERROR) {}
    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (!tex) return 0;  // (review: Nemotron Ultra)
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    GLC_COMPRESSED_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, fmt, (GLsizei)w, (GLsizei)h, 0,
                           (GLsizei)(d.size() - 16), d.data() + 16);
    if (glGetError() != GL_NO_ERROR) {
        std::cout << "[TexPack] GL rejected ASTC " << path << std::endl;
        glDeleteTextures(1, &tex);
        return 0;
    }
    return tex;
}

static bool read_astc(const std::string& path, std::vector<uint8_t>& d, GLenum& fmt,
                      uint32_t& w, uint32_t& h, bool quiet) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    d.resize((size_t)std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    const bool ok = std::fread(d.data(), 1, d.size(), f) == d.size();
    std::fclose(f);
    if (!ok || d.size() < 16) return false;
    const uint32_t magic = d[0] | d[1] << 8 | d[2] << 16 | (uint32_t)d[3] << 24;
    const int bx = d[4], by = d[5], bz = d[6];
    w = d[7] | d[8] << 8 | d[9] << 16;
    h = d[10] | d[11] << 8 | d[12] << 16;
    const uint32_t z = d[13] | d[14] << 8 | d[15] << 16;
    static const int kSizes[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
                                      {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    int idx = -1;
    for (int i = 0; i < 14; ++i)
        if (kSizes[i][0] == bx && kSizes[i][1] == by) idx = i;
    const size_t bytes = (size_t)((w + bx - 1) / bx) * ((h + by - 1) / by) * 16;
    if (magic != 0x5CA1AB13u || bz != 1 || z != 1 || idx < 0 || !w || !h || d.size() != 16 + bytes) {
        if (!quiet) std::cout << "[TexPack] bad ASTC file " << path << std::endl;
        return false;
    }
    fmt = 0x93B0 + idx;
    return true;
}

// A texture-pack replacement read from disk: level 0 plus, only when the
// original is mipmapped, its mip files <pack>/mips/<stem>.<level>.astc|png
// (tools: local/texwork/upscale3d.py; without mips a 2x course texture
// shimmered at a distance more than the original). Read on the pack I/O
// thread (NWII_TEXPACK_SYNC=1: inline, as before), uploaded on the GL thread
// by pack_upload. Reading the 1..6 files of a texture synchronously on first
// use stalled the GL thread for whole frames at explosions and item hits.
struct PackLevel {
    std::vector<uint8_t> data;  // ASTC: the whole file (16-byte header); PNG: RGBA8
    GLenum fmt = 0;             // ASTC GL format; 0: RGBA8
    uint32_t w = 0, h = 0;
};
struct PackJob {
    std::string file;
    bool astc = false;
    int orig_levels = 0;
    uint32_t stage_w = 0;
    std::vector<PackLevel> levels;  // [0]: base level
    int shift = 0;                  // log2 of the upscale
    size_t file_bytes = 0;
    uint32_t frame = 0;             // queued at (begin_frame drops unclaimed reads)
    std::atomic<int> state{0};      // 0 queued, 1 read, 2 failed
};

static bool read_pack_level(const std::string& path, bool astc, PackLevel& lv, bool quiet) {
    if (astc) return read_astc(path, lv.data, lv.fmt, lv.w, lv.h, quiet);
    int w = 0, h = 0, c = 0;
    stbi_uc* px = stbi_load(path.c_str(), &w, &h, &c, 4);
    if (!px) return false;
    lv.data.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    lv.fmt = 0;
    lv.w = (uint32_t)w;
    lv.h = (uint32_t)h;
    return true;
}

// File I/O only (any thread).
static void pack_read(PackJob& j) {
    j.levels.emplace_back();
    if (!read_pack_level(j.file, j.astc, j.levels[0], false)) {
        j.state.store(2, std::memory_order_release);
        return;
    }
    while (j.stage_w && (j.stage_w << (j.shift + 1)) <= j.levels[0].w) ++j.shift;
    j.file_bytes = j.levels[0].data.size();
    if (j.orig_levels > 0) {
        const std::filesystem::path fp(j.file);
        const auto dir = fp.parent_path() / "mips";
        const std::string stem = fp.stem().string();
        for (int l = 1; l <= j.orig_levels + j.shift; ++l) {
            PackLevel lv;
            const std::string path = (dir / (stem + "." + std::to_string(l))).string() +
                                     (j.astc ? ".astc" : ".png");
            if (!read_pack_level(path, j.astc, lv, true)) break;
            j.file_bytes += lv.data.size();
            j.levels.push_back(std::move(lv));
        }
    }
    j.state.store(1, std::memory_order_release);
}

static void upload_pack_level(int level, const PackLevel& lv) {
    if (lv.fmt) {
        GLC_COMPRESSED_TEX_IMAGE_2D(GL_TEXTURE_2D, level, lv.fmt, (GLsizei)lv.w, (GLsizei)lv.h, 0,
                                    (GLsizei)(lv.data.size() - 16), lv.data.data() + 16);
    } else {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, level, GL_RGBA, (GLsizei)lv.w, (GLsizei)lv.h, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, lv.data.data());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
}

// GL thread: the texture with its mips and LOD shift (as the original has:
// GX mode0 mip filter and mode1 max LOD), or 0. Sets the GPU bytes counted
// against the replacement budget.
static GLuint pack_upload(const PackJob& j, size_t& bytes) {
    while (glGetError() != GL_NO_ERROR) {}
    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (!tex) return 0;
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    upload_pack_level(0, j.levels[0]);
    if (j.astc && glGetError() != GL_NO_ERROR) {
        std::cout << "[TexPack] GL rejected ASTC " << j.file << std::endl;
        glDeleteTextures(1, &tex);
        return 0;
    }
    int n = 0;
    for (size_t l = 1; l < j.levels.size(); ++l) {
        upload_pack_level((int)l, j.levels[l]);
        n = (int)l;
    }
    // A PNG without mip files gets glGenerateMipmap.
    if (n == 0 && !j.astc && j.orig_levels > 0) {
        glGenerateMipmap(GL_TEXTURE_2D);
        n = j.orig_levels + j.shift;
    }
    if (n > 0) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, n);
        s_tex_levels[tex] = (uint8_t)n;
    }
    if (j.shift > 0) s_tex_lodshift[tex] = (uint8_t)j.shift;
    const size_t b0 = j.astc ? j.levels[0].data.size()
                             : (size_t)j.levels[0].w * j.levels[0].h * 4;
    bytes = b0 + b0 / 3;  // with mips
    return tex;
}

// One background thread reading pack files, FIFO. Leaked on purpose: the
// detached thread may still wait on the queue at exit.
struct PackIO {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::shared_ptr<PackJob>> q;
    PackIO() {
        std::thread([this] {
            for (;;) {
                std::shared_ptr<PackJob> j;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    cv.wait(lk, [this] { return !q.empty(); });
                    j = std::move(q.front());
                    q.pop_front();
                }
                pack_read(*j);
            }
        }).detach();
    }
    void push(std::shared_ptr<PackJob> j) {
        {
            std::lock_guard<std::mutex> lk(mu);
            q.push_back(std::move(j));
        }
        cv.notify_one();
    }
};
PackIO& pack_io() {
    static PackIO* io = new PackIO;
    return *io;
}
}  // namespace

// Replacement bookkeeping: GPU bytes and the last frame that used each one
// (begin_frame releases the idle ones when over budget), reads in flight,
// and pack files that failed (not retried).
struct ReplInfo {
    size_t bytes;
    uint32_t last_use;
};
static std::unordered_map<GLuint, ReplInfo> s_repl;
static uint32_t s_frame = 0;
static std::unordered_map<TextureKey, std::shared_ptr<PackJob>, TextureKeyHash> s_pending;
static std::unordered_set<std::string> s_pack_failed;

// Texture-pack replacements are bounded by their own budget (the race pack
// holds every course's textures, ~200 MB). They used to be released all at
// once from inside a texture lookup when the budget was crossed: on the 2nd
// or 3rd race, at the first new texture (an item, an explosion), every
// replacement was deleted and reloaded from disk -- a stutter storm. Now only
// replacements unused for kIdleFrames (an earlier course's) are released,
// oldest first, here at the start of a frame and a few per frame; the ones
// the current race uses stay. TextureCache::clear() is no safe point: it
// runs from inside a lookup too, when the regular cache crosses its own
// count/byte bound.
void TextureCache::begin_frame() {
    ++memo_gen;
    ++s_frame;
    // Reads finished but not claimed for a while (the texture went away):
    // drop their buffers.
    if ((s_frame & 63) == 0 && !s_pending.empty())
        for (auto p = s_pending.begin(); p != s_pending.end();)
            if (p->second->state.load(std::memory_order_acquire) != 0 &&
                s_frame - p->second->frame > 120)
                p = s_pending.erase(p);
            else
                ++p;
    static constexpr size_t kMaxReplacedBytes = 64u << 20;
    static constexpr uint32_t kIdleFrames = 300;  // ~12-15 s in a race
    if (s_replaced_bytes <= kMaxReplacedBytes || (s_frame & 15) != 0) return;
    std::vector<std::pair<uint32_t, TextureKey>> idle;
    for (const auto& [k, t] : replaced) {
        const auto i = s_repl.find(t);
        const uint32_t last = i == s_repl.end() ? 0 : i->second.last_use;
        if (s_frame - last > kIdleFrames) idle.emplace_back(last, k);
    }
    if (idle.empty()) return;
    std::sort(idle.begin(), idle.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    uint32_t freed = 0;
    for (const auto& e : idle) {
        if (s_replaced_bytes <= kMaxReplacedBytes || freed >= 32) break;
        const auto r = replaced.find(e.second);
        if (r == replaced.end()) continue;
        GLuint t = r->second;
        glDeleteTextures(1, &t);
        s_tex_levels.erase(t);
        s_tex_lodshift.erase(t);
        if (const auto i = s_repl.find(t); i != s_repl.end()) {
            s_replaced_bytes -= std::min(i->second.bytes, s_replaced_bytes);
            s_repl.erase(i);
        }
        replaced.erase(r);
        ++freed;
    }
    nwii::hitch::add(nwii::hitch::g.repl_evict, freed);
    static uint32_t logs = 0;
    if (freed && logs++ < 50)
        std::cout << "[TexPack] released " << freed << " idle replacements (budget), "
                  << (s_replaced_bytes >> 20) << " MB left" << std::endl;
}

// NWII_TEXDUMP=<dir>: write every newly decoded texture as a TGA (debug).
static void dump_texture(const gx::TexStage& stage, const void* rgba) {
    static const char* dir = NWII_GETENV("NWII_TEXDUMP");
    if (!dir) return;
    char path[512];
    std::snprintf(path, sizeof(path), "%s/tex_%08X_%ux%u_f%u.tga", dir, stage.base_addr,
                  stage.width, stage.height, stage.format);
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    unsigned char header[18] = {0, 0, 2};
    header[12] = stage.width & 0xFF; header[13] = (stage.width >> 8) & 0xFF;
    header[14] = stage.height & 0xFF; header[15] = (stage.height >> 8) & 0xFF;
    header[16] = 32; header[17] = 0x28; // top-left origin, 8 alpha bits
    std::fwrite(header, 1, sizeof(header), f);
    const auto* px = static_cast<const unsigned char*>(rgba);
    for (uint32_t i = 0; i < stage.width * stage.height; ++i) {
        const unsigned char bgra[4] = {px[i * 4 + 2], px[i * 4 + 1], px[i * 4], px[i * 4 + 3]};
        std::fwrite(bgra, 1, 4, f);
    }
    std::fclose(f);
}

const uint8_t* TextureCache::src_ptr(CPUContext& ctx, uint32_t addr, uint32_t n) {
    const uint32_t p = addr & 0x3FFFFFFF;
    if (snap_ && p >= snap_base_ && p + n <= snap_base_ + snap_->size())
        return snap_->data() + (p - snap_base_);
    return ctx.mmu.ram_ptr(p, n);
}

GLuint TextureCache::get_texture(CPUContext& ctx, const gx::TexStage& stage) {
    static const bool enabled = [] {
        const char* e = NWII_GETENV("NWII_TEXMEMO");
        return !(e && e[0] == '0');
    }();
    if (!enabled || nwii::texsnap::g_count.load(std::memory_order_relaxed))
        return get_texture_uncached(ctx, stage);
    // EFB copies first: one made later in the frame at a memoized address
    // must win.
    static const bool no_efb = NWII_GETENV("NWII_NOEFBTEX") != nullptr;
    if (!no_efb)
        if (GLuint efb = find_efb_texture(stage.base_addr))
            return efb;
    const uint32_t size_key = stage.width | stage.height << 11 | uint32_t(stage.format) << 22;
    const uint32_t tlut_key = stage.tlut_offset | uint32_t(stage.tlut_format) << 24;
    const bool paletted = stage.format >= 8 && stage.format <= 10;
    const uint32_t tlut_gen = paletted ? gx::g_tlut_generation : 0;
    uint32_t h = stage.base_addr * 2654435761u ^ size_key * 40503u ^ tlut_key;
    h ^= h >> 15;
    MemoEntry* slot = nullptr;
    for (uint32_t probe = 0; probe < 8; ++probe) {
        MemoEntry& e = memo[(h + probe) & (kMemoSize - 1)];
        if (e.gen != memo_gen) {          // stale entries count as free
            if (!slot) slot = &e;
            continue;
        }
        if (e.base_addr == stage.base_addr && e.size_key == size_key &&
            e.tlut_key == tlut_key && e.tlut_gen == tlut_gen)
            return e.tex;
    }
    const GLuint tex = get_texture_uncached(ctx, stage);
    if (slot)
        *slot = {stage.base_addr, size_key, tlut_key, tlut_gen, memo_gen, tex};
    return tex;
}

GLuint TextureCache::get_texture_uncached(CPUContext& ctx, const gx::TexStage& stage) {
    // A video frame still being decoded into these texels (THP, async).
    nwii::thp::WaitPending(stage.base_addr & 0x3FFFFFFF, uint32_t(stage.width) * stage.height * 4);
    static const bool no_efb = NWII_GETENV("NWII_NOEFBTEX") != nullptr;
    if (!no_efb)
        if (GLuint efb = find_efb_texture(stage.base_addr))
            return efb;
    uint32_t size = texture_data_size(stage.width, stage.height, stage.format);
    uint32_t stride = size > 32 * 4096 ? size / 4096 : 32;
    uint32_t hash = 2166136261u;

    // Texels copied out at a draw-done (tex_snap.h): decode from that copy.
    struct SnapScope {
        TextureCache& tc;
        ~SnapScope() { tc.snap_.reset(); }
    } snap_scope{*this};
    snap_ = nwii::texsnap::Find(stage.base_addr & 0x3FFFFFFF, size);
    snap_base_ = stage.base_addr & 0x3FFFFFFF;
    if (snap_) {
        // Only where the game has since cleared the texels (freed): live
        // textures that change (video planes) keep reading guest RAM.
        if (const uint8_t* live = ctx.mmu.ram_ptr(snap_base_, size)) {
            uint32_t i = 0;
            while (i < size && !live[i]) ++i;
            if (i < size) snap_.reset();
        }
    }

    if (const uint8_t* p = snap_ ? snap_->data() : ctx.mmu.get_ptr(stage.base_addr)) {
        for (uint32_t off = 0; off + 4 <= size; off += stride) {
            uint32_t w;
            std::memcpy(&w, p + off, 4);
            hash = (hash ^ w) * 16777619u;
        }
    }

    // hash exactly like the texel data (Dolphin XORs a TLUT hash into its

    
    
    uint32_t palette_entries = 0;
    if (stage.format == 8)        
        palette_entries = 16;
    else if (stage.format == 9)   
        palette_entries = 256;
    else if (stage.format == 10)  
        palette_entries = 16384;

    {
        uint32_t tl_bytes = palette_entries * 2;
        uint32_t tl_off = stage.tlut_offset;
        if (tl_off < sizeof(gx::g_state.tlutMem)) {
            uint32_t avail = (uint32_t)sizeof(gx::g_state.tlutMem) - tl_off;
            if (tl_bytes > avail) tl_bytes = avail;
            const uint8_t* tp = gx::g_state.tlutMem + tl_off;
            uint32_t i = 0;
            for (; i + 4 <= tl_bytes; i += 4) {
                uint32_t w;
                std::memcpy(&w, tp + i, 4);
                hash = (hash ^ w) * 16777619u;
            }
            for (; i < tl_bytes; ++i)
                hash = (hash ^ tp[i]) * 16777619u;
        }
    }

    TextureKey key = {stage.base_addr, stage.width, stage.height,
                      stage.format, stage.tlut_offset, stage.tlut_format, hash};

    // Texture pack: replaced textures live in their own map (own GL objects,
    // their size differs from the GX one); checked first, as the original
    // may be in the cache too (drawn while the pack files were being read).
    if (!replaced.empty())
        if (auto r = replaced.find(key); r != replaced.end()) {
            if (auto i = s_repl.find(r->second); i != s_repl.end()) i->second.last_use = s_frame;
            return r->second;
        }
    auto finish_pack = [&](PackJob& job) -> GLuint {
        nwii::hitch::Scope hitch_pack(nwii::hitch::g.pack_us);
        size_t bytes = 0;
        const GLuint rtex = pack_upload(job, bytes);
        if (!rtex) {
            s_pack_failed.insert(job.file);
            return 0;
        }
        nwii::hitch::add(nwii::hitch::g.packloads);
        nwii::hitch::add64(nwii::hitch::g.pack_bytes, job.file_bytes);
        s_replaced_bytes += bytes;
        s_repl[rtex] = {bytes, s_frame};
        std::cout << "[TexPack] replaced " << stage.width << "x" << stage.height
                  << " f" << stage.format << " with " << job.file << std::endl;
        texpack_check(*this, ctx, stage, job.file);
        replaced[key] = rtex;
        // The original drawn meanwhile is no longer needed.
        if (auto o = cache.find(key); o != cache.end()) {
            GLuint t = o->second;
            glDeleteTextures(1, &t);
            s_tex_levels.erase(t);
            if (auto b = s_tex_bytes.find(t); b != s_tex_bytes.end()) {
                g_tex_cache_bytes -= b->second;
                s_tex_bytes.erase(b);
            }
            cache.erase(o);
            g_tex_cache_count = cache.size();
        }
        return rtex;
    };
    bool pack_pending = false;
    if (!s_pending.empty())
        if (auto p = s_pending.find(key); p != s_pending.end()) {
            const int st = p->second->state.load(std::memory_order_acquire);
            if (st == 0) {
                pack_pending = true;  // still reading: the original meanwhile
            } else {
                std::shared_ptr<PackJob> job = std::move(p->second);
                s_pending.erase(p);
                if (st == 1) {
                    if (GLuint rtex = finish_pack(*job)) return rtex;
                } else {
                    s_pack_failed.insert(job->file);
                }
            }
        }

    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second;
    }

    if (!pack_pending && !texpack().files.empty() && palette_entries == 0) {
        if (const uint8_t* raw = src_ptr(ctx, stage.base_addr, size)) {
            auto f = texpack().files.find(texpack_hash(raw, size));
            if (f != texpack().files.end() && !s_pack_failed.count(f->second)) {
                auto job = std::make_shared<PackJob>();
                job->file = f->second;
                job->astc = f->second.size() > 5 &&
                            f->second.compare(f->second.size() - 5, 5, ".astc") == 0;
                job->orig_levels =
                    ((stage.mode0 >> 5) & 3) ? (int)((stage.mode1 >> 8) & 0xFF) / 16 : 0;
                job->stage_w = stage.width;
                job->frame = s_frame;
                static const bool sync = NWII_GETENV("NWII_TEXPACK_SYNC") != nullptr;
                if (sync) {
                    {
                        nwii::hitch::Scope hitch_read(nwii::hitch::g.pack_us);
                        pack_read(*job);
                    }
                    if (job->state.load() == 1) {
                        if (GLuint rtex = finish_pack(*job)) return rtex;
                    } else {
                        s_pack_failed.insert(job->file);
                    }
                } else {
                    // Drawn with the original until the files are read
                    // (usually the next frame or two).
                    pack_io().push(job);
                    s_pending[key] = std::move(job);
                    nwii::hitch::add(nwii::hitch::g.pack_queued);
                }
            }
        }
    }

    // Regular decode + upload (NWII_HITCHLOG: count and time).
    nwii::hitch::Scope hitch_dec(nwii::hitch::g.decode_us);
    nwii::hitch::add(nwii::hitch::g.decodes);

    // Bounded by count and by bytes: decoded to RGBA8, a race's textures take
    // several times their GX size, and the GPU's memory is the system RAM.
    static constexpr size_t kMaxTexBytes = 96u << 20;
    if (cache.size() > 512 || g_tex_cache_bytes.load() > kMaxTexBytes)
        clear();

    // Recycle the older texture of this slot when it already holds two.
    TextureKey slot_key = key;
    slot_key.data_hash = 0;
    Slot& slot = slots[slot_key];
    GLuint tex = 0;
    if (slot.count == 2) {
        auto old = cache.find(slot.keys[0]);
        if (old != cache.end()) {
            tex = old->second;
            cache.erase(old);
        }
        slot.keys[0] = slot.keys[1];
        slot.count = 1;
    }
    slot.keys[slot.count++] = key;
    const bool reuse = tex != 0;
    if (!reuse) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    } else {
        glBindTexture(GL_TEXTURE_2D, tex);
    }

    // I8 straight from guest RAM: untile into one byte per texel and upload
    // as R8 with an RRRR swizzle (sampled as {i, i, i, i}, as before), a
    // quarter of the RGBA upload. THP video planes are I8 and change every
    // frame, so this is the hot case.
    static const bool texdump = NWII_GETENV("NWII_TEXDUMP") != nullptr ||
                                NWII_GETENV("NWII_NOI8FAST") != nullptr;
    const uint8_t* i8 = nullptr;
    if (stage.format == (uint32_t)TextureFormat::I8 && !texdump &&
        stage.width % 8 == 0 && stage.height % 4 == 0)
        i8 = src_ptr(ctx, stage.base_addr, size);
    if (i8) {
        const uint32_t w = stage.width, h = stage.height;
        i8_scratch.resize(size_t(w) * h);
        uint8_t* out = i8_scratch.data();
        for (uint32_t ty = 0; ty < h; ty += 4)
            for (uint32_t tx = 0; tx < w; tx += 8, i8 += 32)
                for (uint32_t r = 0; r < 4; ++r)
                    std::memcpy(out + size_t(ty + r) * w + tx, i8 + r * 8, 8);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (reuse) {
            GLC_TEX_SUB_IMAGE_2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RED, GL_UNSIGNED_BYTE, out);
        } else {
            GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, out);
            tex_account(tex, w * h);
            const GLint swz[4] = {GL_RED, GL_RED, GL_RED, GL_RED};
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, swz[0]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, swz[1]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, swz[2]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, swz[3]);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    } else {
        ++g_tex_decodes;
        Image img = decode_texture(ctx, stage);
        dump_texture(stage, img.data);
        if (reuse)
            GLC_TEX_SUB_IMAGE_2D(GL_TEXTURE_2D, 0, 0, 0, stage.width, stage.height, GL_RGBA, GL_UNSIGNED_BYTE, img.data);
        else
        {
            GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, GL_RGBA, stage.width, stage.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, img.data);
            tex_account(tex, stage.width * stage.height * 4);
        }
        UnloadImage(img);
        // Mip levels: stored after level 0 in guest RAM, each half the size
        // (rounded down, at least 1), when the sampler's min filter uses
        // mipmaps (TX_SETMODE0 bits 5-6) and TX_SETMODE1 allows LOD > 0.
        // Decoded only when the texture is created; the renderer uses a
        // mipmapping filter only on textures that have them.
        int nlev = 0;
        static const bool s_nomips = NWII_GETENV("NWII_NOMIPS") != nullptr;
        if (!reuse && !s_nomips && ((stage.mode0 >> 5) & 3) != 0) {
            const uint32_t max_lod = (stage.mode1 >> 8) & 0xFF;
            nlev = int(max_lod / 16);
            uint32_t w = stage.width, h = stage.height;
            int fit = 0;
            while ((w >> (fit + 1)) >= 1 && (h >> (fit + 1)) >= 1) ++fit;
            nlev = std::min(nlev, std::min(fit, 10));
            gx::TexStage lv = stage;
            uint32_t bytes = 0;
            for (int l = 1; l <= nlev; ++l) {
                lv.base_addr += texture_data_size(lv.width, lv.height, lv.format);
                lv.width = std::max(1u, lv.width / 2);
                lv.height = std::max(1u, lv.height / 2);
                if (!src_ptr(ctx, lv.base_addr,
                                     texture_data_size(lv.width, lv.height, lv.format))) {
                    nlev = l - 1;
                    break;
                }
                Image li = decode_texture(ctx, lv);
                GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, l, GL_RGBA, lv.width, lv.height, 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, li.data);
                UnloadImage(li);
                bytes += lv.width * lv.height * 4;
            }
            if (nlev > 0) tex_account(tex, stage.width * stage.height * 4 + bytes);
        }
        if (!reuse) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, nlev);
            if (nlev > 0) s_tex_levels[tex] = uint8_t(nlev);
            else s_tex_levels.erase(tex);
        }
    }

    cache[key] = tex;
    g_tex_cache_count = cache.size();
    return tex;
}

static uint8_t s_c4to8[16];
static Color s_rgb565_table[65536];
static Color s_rgb5a3_table[65536];

struct TextureLUTInitializer {
    TextureLUTInitializer() {
        for (uint32_t i = 0; i < 16; ++i) {
            s_c4to8[i] = c4to8(i);
        }
        for (uint32_t c = 0; c < 65536; ++c) {
            s_rgb565_table[c] = {
                c5to8((c >> 11) & 0x1F),
                c6to8((c >> 5) & 0x3F),
                c5to8(c & 0x1F),
                255
            };
            if (c & 0x8000) {
                s_rgb5a3_table[c] = {
                    c5to8((c >> 10) & 0x1F),
                    c5to8((c >> 5) & 0x1F),
                    c5to8(c & 0x1F),
                    255
                };
            } else {
                s_rgb5a3_table[c] = {
                    c4to8((c >> 8) & 0xF),
                    c4to8((c >> 4) & 0xF),
                    c4to8(c & 0xF),
                    c3to8((c >> 12) & 0x7)
                };
            }
        }
    }
};
static TextureLUTInitializer g_lut_init;

static inline uint16_t read_be16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}

static inline uint32_t read_be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

static inline Color unpack_rgb565(uint16_t c) {
    return s_rgb565_table[c];
}

static inline Color unpack_rgb5a3(uint16_t c) {
    return s_rgb5a3_table[c];
}

static uint32_t get_tile_address(uint32_t x, uint32_t y, uint32_t bw, uint32_t bh, uint32_t bpp, uint32_t width) {
    uint32_t tiles_x = (width + bw - 1) / bw;
    uint32_t tx = x / bw;
    uint32_t ty = y / bh;
    uint32_t in_tile_x = x % bw;
    uint32_t in_tile_y = y % bh;

    uint32_t tile_idx = ty * tiles_x + tx;
    uint32_t tile_offset = tile_idx * bw * bh * bpp / 8;
    uint32_t in_tile_offset = (in_tile_y * bw + in_tile_x) * bpp / 8;

    return tile_offset + in_tile_offset;
}

static bool s_force_slow = false;  // NWII_DECODECHECK: take the old per-byte path

// Fast GX texture decoders (one RAM pointer, block by block, lookup tables),
// bit-identical to the old per-byte ones kept as the fallback. Written with Gemini.
static Image decode_texture_impl(TextureCache& tc, CPUContext& ctx, const gx::TexStage& stage);
// NWII_DECODECHECK: decode every texture with both the fast and the old
// per-byte path and report any difference (they must be bit-identical).
Image TextureCache::decode_texture(CPUContext& ctx, const gx::TexStage& stage) {
    static const bool check = NWII_GETENV("NWII_DECODECHECK") != nullptr;
    Image img = decode_texture_impl(*this, ctx, stage);
    if (check) {
        s_force_slow = true;
        Image ref = decode_texture_impl(*this, ctx, stage);
        s_force_slow = false;
        static int reports = 0;
        const size_t n = (size_t)stage.width * stage.height * sizeof(Color);
        if (std::memcmp(img.data, ref.data, n) != 0 && reports++ < 40) {
            size_t first = 0;
            while (((const uint8_t*)img.data)[first] == ((const uint8_t*)ref.data)[first]) ++first;
            printf("[DECODECHECK] MISMATCH f%u %ux%u at byte %zu\n", stage.format, stage.width,
                   stage.height, first);
        }
        static uint32_t checked = 0;
        if ((++checked & 255) == 0) printf("[DECODECHECK] %u textures checked\n", checked);
        UnloadImage(ref);
    }
    return img;
}

static Image decode_texture_impl(TextureCache& tc, CPUContext& ctx, const gx::TexStage& stage) {
    uint32_t width = stage.width, height = stage.height;
    Image img = GenImageColor(width, height, BLANK);
    Color* pixels = (Color*)img.data;
    uint32_t addr = stage.base_addr;

    switch ((TextureFormat)stage.format) {
        case TextureFormat::I4:     tc.decode_i4(ctx, addr, width, height, pixels); break;
        case TextureFormat::I8:     tc.decode_i8(ctx, addr, width, height, pixels); break;
        case TextureFormat::IA4:    tc.decode_ia4(ctx, addr, width, height, pixels); break;
        case TextureFormat::IA8:    tc.decode_ia8(ctx, addr, width, height, pixels); break;
        case TextureFormat::RGB565: tc.decode_rgb565(ctx, addr, width, height, pixels); break;
        case TextureFormat::RGB5A3: tc.decode_rgb5a3(ctx, addr, width, height, pixels); break;
        case TextureFormat::RGBA8:  tc.decode_rgba8(ctx, addr, width, height, pixels); break;
        case TextureFormat::C4:
        case TextureFormat::C8:
        case TextureFormat::C14X2:  tc.decode_paletted(ctx, stage, pixels); break;
        case TextureFormat::CMPR:   tc.decode_cmpr(ctx, addr, width, height, pixels); break;
        default:
            std::cout << "[TextureCache] Unknown texture format: "
                      << (int)stage.format << std::endl;
            for (uint32_t i = 0; i < width * height; i++) pixels[i] = MAGENTA;
            break;
    }

    return img;
}

void TextureCache::decode_i4(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out) {
    uint32_t tiles_x = (width + 7) / 8;
    uint32_t tiles_y = (height + 7) / 8;
    uint32_t total_bytes = tiles_x * tiles_y * 32;
    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x += 2) {
                uint32_t offset = get_tile_address(x, y, 8, 8, 4, width);
                uint8_t b = ctx.mmu.read8(addr + offset);
                uint8_t i1 = s_c4to8[b >> 4];
                uint8_t i2 = s_c4to8[b & 0x0F];
                out[y * width + x] = {i1, i1, i1, i1};
                if (x + 1 < width) out[y * width + x + 1] = {i2, i2, i2, i2};
            }
        }
        return;
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * 8;
        uint32_t max_bh = std::min(8u, height - base_y);
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * 8;
            uint32_t max_bw = std::min(8u, width - base_x);
            for (uint32_t py = 0; py < max_bh; ++py) {
                Color* row_out = out + (base_y + py) * width + base_x;
                const uint8_t* row_src = tile_ptr + py * 4;
                for (uint32_t px = 0; px < max_bw; px += 2) {
                    uint8_t b = row_src[px / 2];
                    uint8_t i1 = s_c4to8[b >> 4];
                    row_out[px] = {i1, i1, i1, i1};
                    if (px + 1 < max_bw) {
                        uint8_t i2 = s_c4to8[b & 0x0F];
                        row_out[px + 1] = {i2, i2, i2, i2};
                    }
                }
            }
            tile_ptr += 32;
        }
    }
}

void TextureCache::decode_i8(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out) {
    uint32_t tiles_x = (width + 7) / 8;
    uint32_t tiles_y = (height + 3) / 4;
    uint32_t total_bytes = tiles_x * tiles_y * 32;
    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                uint32_t offset = get_tile_address(x, y, 8, 4, 8, width);
                uint8_t i = ctx.mmu.read8(addr + offset);
                out[y * width + x] = {i, i, i, i};
            }
        }
        return;
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * 4;
        uint32_t max_bh = std::min(4u, height - base_y);
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * 8;
            uint32_t max_bw = std::min(8u, width - base_x);
            for (uint32_t py = 0; py < max_bh; ++py) {
                Color* row_out = out + (base_y + py) * width + base_x;
                const uint8_t* row_src = tile_ptr + py * 8;
                for (uint32_t px = 0; px < max_bw; ++px) {
                    uint8_t i = row_src[px];
                    row_out[px] = {i, i, i, i};
                }
            }
            tile_ptr += 32;
        }
    }
}

void TextureCache::decode_ia4(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out) {
    uint32_t tiles_x = (width + 7) / 8;
    uint32_t tiles_y = (height + 3) / 4;
    uint32_t total_bytes = tiles_x * tiles_y * 32;
    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                uint32_t offset = get_tile_address(x, y, 8, 4, 8, width);
                uint8_t b = ctx.mmu.read8(addr + offset);
                uint8_t a = s_c4to8[b >> 4];
                uint8_t i = s_c4to8[b & 0x0F];
                out[y * width + x] = {i, i, i, a};
            }
        }
        return;
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * 4;
        uint32_t max_bh = std::min(4u, height - base_y);
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * 8;
            uint32_t max_bw = std::min(8u, width - base_x);
            for (uint32_t py = 0; py < max_bh; ++py) {
                Color* row_out = out + (base_y + py) * width + base_x;
                const uint8_t* row_src = tile_ptr + py * 8;
                for (uint32_t px = 0; px < max_bw; ++px) {
                    uint8_t b = row_src[px];
                    uint8_t a = s_c4to8[b >> 4];
                    uint8_t i = s_c4to8[b & 0x0F];
                    row_out[px] = {i, i, i, a};
                }
            }
            tile_ptr += 32;
        }
    }
}

void TextureCache::decode_ia8(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out) {
    uint32_t tiles_x = (width + 3) / 4;
    uint32_t tiles_y = (height + 3) / 4;
    uint32_t total_bytes = tiles_x * tiles_y * 32;
    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                uint32_t offset = get_tile_address(x, y, 4, 4, 16, width);
                uint8_t a = ctx.mmu.read8(addr + offset);
                uint8_t i = ctx.mmu.read8(addr + offset + 1);
                out[y * width + x] = {i, i, i, a};
            }
        }
        return;
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * 4;
        uint32_t max_bh = std::min(4u, height - base_y);
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * 4;
            uint32_t max_bw = std::min(4u, width - base_x);
            for (uint32_t py = 0; py < max_bh; ++py) {
                Color* row_out = out + (base_y + py) * width + base_x;
                const uint8_t* row_src = tile_ptr + py * 8;
                for (uint32_t px = 0; px < max_bw; ++px) {
                    uint8_t a = row_src[px * 2];
                    uint8_t i = row_src[px * 2 + 1];
                    row_out[px] = {i, i, i, a};
                }
            }
            tile_ptr += 32;
        }
    }
}

void TextureCache::decode_rgb565(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out) {
    uint32_t tiles_x = (width + 3) / 4;
    uint32_t tiles_y = (height + 3) / 4;
    uint32_t total_bytes = tiles_x * tiles_y * 32;
    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                uint32_t offset = get_tile_address(x, y, 4, 4, 16, width);
                out[y * width + x] = s_rgb565_table[ctx.mmu.read16(addr + offset)];
            }
        }
        return;
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * 4;
        uint32_t max_bh = std::min(4u, height - base_y);
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * 4;
            uint32_t max_bw = std::min(4u, width - base_x);
            for (uint32_t py = 0; py < max_bh; ++py) {
                Color* row_out = out + (base_y + py) * width + base_x;
                const uint8_t* row_src = tile_ptr + py * 8;
                for (uint32_t px = 0; px < max_bw; ++px) {
                    uint16_t c = read_be16(row_src + px * 2);
                    row_out[px] = s_rgb565_table[c];
                }
            }
            tile_ptr += 32;
        }
    }
}

void TextureCache::decode_rgb5a3(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out) {
    uint32_t tiles_x = (width + 3) / 4;
    uint32_t tiles_y = (height + 3) / 4;
    uint32_t total_bytes = tiles_x * tiles_y * 32;
    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                uint32_t offset = get_tile_address(x, y, 4, 4, 16, width);
                out[y * width + x] = s_rgb5a3_table[ctx.mmu.read16(addr + offset)];
            }
        }
        return;
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * 4;
        uint32_t max_bh = std::min(4u, height - base_y);
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * 4;
            uint32_t max_bw = std::min(4u, width - base_x);
            for (uint32_t py = 0; py < max_bh; ++py) {
                Color* row_out = out + (base_y + py) * width + base_x;
                const uint8_t* row_src = tile_ptr + py * 8;
                for (uint32_t px = 0; px < max_bw; ++px) {
                    uint16_t c = read_be16(row_src + px * 2);
                    row_out[px] = s_rgb5a3_table[c];
                }
            }
            tile_ptr += 32;
        }
    }
}

void TextureCache::decode_rgba8(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out) {
    uint32_t tiles_x = (width + 3) / 4;
    uint32_t tiles_y = (height + 3) / 4;
    uint32_t total_bytes = tiles_x * tiles_y * 64;
    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                uint32_t tx = x / 4;
                uint32_t ty = y / 4;
                uint32_t tile_idx = ty * tiles_x + tx;
                uint32_t tile_offset = tile_idx * 64;
                uint32_t in_tile_x = x % 4;
                uint32_t in_tile_y = y % 4;
                uint32_t in_tile_offset = (in_tile_y * 4 + in_tile_x) * 2;

                uint16_t ar = ctx.mmu.read16(addr + tile_offset + in_tile_offset);
                uint16_t gb = ctx.mmu.read16(addr + tile_offset + 32 + in_tile_offset);

                out[y * width + x] = {
                    (uint8_t)(ar & 0xFF),
                    (uint8_t)(gb >> 8),
                    (uint8_t)(gb & 0xFF),
                    (uint8_t)(ar >> 8)
                };
            }
        }
        return;
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * 4;
        uint32_t max_bh = std::min(4u, height - base_y);
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * 4;
            uint32_t max_bw = std::min(4u, width - base_x);
            for (uint32_t py = 0; py < max_bh; ++py) {
                Color* row_out = out + (base_y + py) * width + base_x;
                const uint8_t* ar_src = tile_ptr + py * 8;
                const uint8_t* gb_src = tile_ptr + 32 + py * 8;
                for (uint32_t px = 0; px < max_bw; ++px) {
                    uint8_t a = ar_src[px * 2];
                    uint8_t r = ar_src[px * 2 + 1];
                    uint8_t g = gb_src[px * 2];
                    uint8_t b = gb_src[px * 2 + 1];
                    row_out[px] = {r, g, b, a};
                }
            }
            tile_ptr += 64;
        }
    }
}

void TextureCache::decode_paletted(CPUContext& ctx, const gx::TexStage& stage, Color* out) {
    uint32_t width = stage.width, height = stage.height, addr = stage.base_addr;

    auto lookup = [&](uint32_t index) -> Color {
        uint32_t off = stage.tlut_offset + index * 2;
        if (off + 1 >= sizeof(g_state.tlutMem)) return MAGENTA;
        uint16_t entry = (g_state.tlutMem[off] << 8) | g_state.tlutMem[off + 1];
        switch (stage.tlut_format) {
            case 0: {
                uint8_t a = entry >> 8, i = entry & 0xFF;
                return {i, i, i, a};
            }
            case 1: return s_rgb565_table[entry];
            default: return s_rgb5a3_table[entry];
        }
    };

    auto fmt = (TextureFormat)stage.format;
    uint32_t bw = (fmt == TextureFormat::C14X2) ? 4 : 8;
    uint32_t bh = (fmt == TextureFormat::C4) ? 8 : 4;
    uint32_t bpp = (fmt == TextureFormat::C14X2) ? 16 : ((fmt == TextureFormat::C8) ? 8 : 4);
    uint32_t tiles_x = (width + bw - 1) / bw;
    uint32_t tiles_y = (height + bh - 1) / bh;
    uint32_t total_bytes = tiles_x * tiles_y * bw * bh * bpp / 8;

    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                uint32_t index;
                switch (fmt) {
                    case TextureFormat::C4: {
                        uint32_t offset = get_tile_address(x & ~1u, y, 8, 8, 4, width);
                        uint8_t b = ctx.mmu.read8(addr + offset);
                        index = (x & 1) ? (b & 0x0F) : (b >> 4);
                        break;
                    }
                    case TextureFormat::C8: {
                        uint32_t offset = get_tile_address(x, y, 8, 4, 8, width);
                        index = ctx.mmu.read8(addr + offset);
                        break;
                    }
                    default: {
                        uint32_t offset = get_tile_address(x, y, 4, 4, 16, width);
                        index = ctx.mmu.read16(addr + offset) & 0x3FFF;
                        break;
                    }
                }
                out[y * width + x] = lookup(index);
            }
        }
        return;
    }

    uint32_t num_lut_entries = (fmt == TextureFormat::C4) ? 16 : ((fmt == TextureFormat::C8) ? 256 : 16384);
    Color palette[16384];
    for (uint32_t i = 0; i < num_lut_entries; ++i) {
        palette[i] = lookup(i);
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * bh;
        uint32_t max_bh = std::min(bh, height - base_y);
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * bw;
            uint32_t max_bw = std::min(bw, width - base_x);
            for (uint32_t py = 0; py < max_bh; ++py) {
                Color* row_out = out + (base_y + py) * width + base_x;
                if (fmt == TextureFormat::C4) {
                    const uint8_t* row_src = tile_ptr + py * 4;
                    for (uint32_t px = 0; px < max_bw; ++px) {
                        uint8_t b = row_src[px / 2];
                        uint32_t idx = (px & 1) ? (b & 0x0F) : (b >> 4);
                        row_out[px] = palette[idx];
                    }
                } else if (fmt == TextureFormat::C8) {
                    const uint8_t* row_src = tile_ptr + py * 8;
                    for (uint32_t px = 0; px < max_bw; ++px) {
                        row_out[px] = palette[row_src[px]];
                    }
                } else {
                    const uint8_t* row_src = tile_ptr + py * 8;
                    for (uint32_t px = 0; px < max_bw; ++px) {
                        uint16_t idx = read_be16(row_src + px * 2) & 0x3FFF;
                        row_out[px] = palette[idx];
                    }
                }
            }
            tile_ptr += 32;
        }
    }
}

void TextureCache::decode_cmpr(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out) {
    uint32_t tiles_x = (width + 7) / 8;
    uint32_t tiles_y = (height + 7) / 8;
    uint32_t total_bytes = tiles_x * tiles_y * 32;
    const uint8_t* src = (const uint8_t*)src_ptr(ctx, addr, total_bytes);

    if (!src || s_force_slow) {
        for (uint32_t ty = 0; ty < tiles_y; ++ty) {
            for (uint32_t tx = 0; tx < tiles_x; ++tx) {
                uint32_t tile_idx = ty * tiles_x + tx;
                uint32_t tile_offset = tile_idx * 32;
                for (uint32_t sb = 0; sb < 4; ++sb) {
                    uint32_t sb_offset = tile_offset + sb * 8;
                    uint16_t c0 = ctx.mmu.read16(addr + sb_offset);
                    uint16_t c1 = ctx.mmu.read16(addr + sb_offset + 2);
                    uint32_t bits = (uint32_t(ctx.mmu.read16(addr + sb_offset + 4)) << 16) |
                                     uint32_t(ctx.mmu.read16(addr + sb_offset + 6));
                    Color color[4];
                    color[0] = s_rgb565_table[c0];
                    color[1] = s_rgb565_table[c1];
                    if (c0 > c1) {
                        color[2] = { uint8_t((2 * color[0].r + color[1].r) / 3),
                                     uint8_t((2 * color[0].g + color[1].g) / 3),
                                     uint8_t((2 * color[0].b + color[1].b) / 3), 255 };
                        color[3] = { uint8_t((color[0].r + 2 * color[1].r) / 3),
                                     uint8_t((color[0].g + 2 * color[1].g) / 3),
                                     uint8_t((color[0].b + 2 * color[1].b) / 3), 255 };
                    } else {
                        color[2] = { uint8_t((color[0].r + color[1].r) / 2),
                                     uint8_t((color[0].g + color[1].g) / 2),
                                     uint8_t((color[0].b + color[1].b) / 2), 255 };
                        color[3] = { 0, 0, 0, 0 };
                    }
                    uint32_t base_x = tx * 8 + (sb & 1) * 4;
                    uint32_t base_y = ty * 8 + (sb / 2) * 4;
                    for (uint32_t py = 0; py < 4; ++py) {
                        uint32_t y = base_y + py;
                        if (y >= height) continue;
                        for (uint32_t px = 0; px < 4; ++px) {
                            uint32_t x = base_x + px;
                            if (x >= width) continue;
                            uint32_t idx = (bits >> (30 - 2 * (py * 4 + px))) & 3;
                            out[y * width + x] = color[idx];
                        }
                    }
                }
            }
        }
        return;
    }

    const uint8_t* tile_ptr = src;
    for (uint32_t ty = 0; ty < tiles_y; ++ty) {
        uint32_t base_y = ty * 8;
        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            uint32_t base_x = tx * 8;
            for (uint32_t sb = 0; sb < 4; ++sb) {
                const uint8_t* sb_ptr = tile_ptr + sb * 8;
                uint16_t c0 = read_be16(sb_ptr);
                uint16_t c1 = read_be16(sb_ptr + 2);
                uint32_t bits = read_be32(sb_ptr + 4);

                Color color[4];
                color[0] = s_rgb565_table[c0];
                color[1] = s_rgb565_table[c1];
                if (c0 > c1) {
                    color[2] = { uint8_t((2 * color[0].r + color[1].r) / 3),
                                 uint8_t((2 * color[0].g + color[1].g) / 3),
                                 uint8_t((2 * color[0].b + color[1].b) / 3), 255 };
                    color[3] = { uint8_t((color[0].r + 2 * color[1].r) / 3),
                                 uint8_t((color[0].g + 2 * color[1].g) / 3),
                                 uint8_t((color[0].b + 2 * color[1].b) / 3), 255 };
                } else {
                    color[2] = { uint8_t((color[0].r + color[1].r) / 2),
                                 uint8_t((color[0].g + color[1].g) / 2),
                                 uint8_t((color[0].b + color[1].b) / 2), 255 };
                    color[3] = { 0, 0, 0, 0 };
                }

                uint32_t sub_x = base_x + (sb & 1) * 4;
                uint32_t sub_y = base_y + (sb / 2) * 4;
                uint32_t max_bh = (sub_y < height) ? std::min(4u, height - sub_y) : 0;
                uint32_t max_bw = (sub_x < width) ? std::min(4u, width - sub_x) : 0;

                for (uint32_t py = 0; py < max_bh; ++py) {
                    Color* row_out = out + (sub_y + py) * width + sub_x;
                    uint32_t shift_base = 30 - py * 8;
                    for (uint32_t px = 0; px < max_bw; ++px) {
                        uint32_t idx = (bits >> (shift_base - px * 2)) & 3;
                        row_out[px] = color[idx];
                    }
                }
            }
            tile_ptr += 32;
        }
    }
}
} 
