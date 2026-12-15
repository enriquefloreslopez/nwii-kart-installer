#pragma once
#include <memory>
#include <vector>

#include "runtime/gl_api.h"
#include "runtime/cpu_context.h"
#include "runtime/gx_state.h"

#include <unordered_map>
#include <cstdint>
#include <cstdlib>

struct Color {
    uint8_t r, g, b, a;
};

struct Image {
    void *data;
    int width;
    int height;
    int mipmaps;
    int format;
};

inline Image GenImageColor(int width, int height, Color color) {
    Image img;
    img.width = width;
    img.height = height;
    img.data = malloc(width * height * sizeof(Color));
    for (int i=0; i<width*height; i++) ((Color*)img.data)[i] = color;
    return img;
}
inline void UnloadImage(Image img) { free(img.data); }

#define BLANK Color{0,0,0,0}
#define MAGENTA Color{255,0,255,255}

namespace nwii::runtime::hle {

enum class TextureFormat {
    I4 = 0, I8 = 1, IA4 = 2, IA8 = 3, RGB565 = 4, RGB5A3 = 5,
    RGBA8 = 6, C4 = 8, C8 = 9, C14X2 = 10, CMPR = 14
};

struct TextureKey {
    uint32_t addr;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t tlut_offset;
    uint32_t tlut_format;
    uint32_t data_hash;

    bool operator==(const TextureKey& other) const {
        return addr == other.addr && width == other.width &&
               height == other.height && format == other.format &&
               tlut_offset == other.tlut_offset &&
               tlut_format == other.tlut_format &&
               data_hash == other.data_hash;
    }
};

struct TextureKeyHash {
    std::size_t operator()(const TextureKey& k) const {
        std::size_t h = k.addr;
        h = h * 31 + k.width;
        h = h * 31 + k.height;
        h = h * 31 + k.format;
        h = h * 31 + k.tlut_offset;
        h = h * 31 + k.tlut_format;
        h = h * 31 + k.data_hash;
        return h;
    }
};

class TextureCache {
public:
    static TextureCache& get();

    GLuint get_texture(CPUContext& ctx, const gx::TexStage& stage);

    // Starts a frame: textures resolved earlier are hashed again. Also the
    // one safe point where texture-pack replacements over budget (idle ones
    // only) are released: never from inside a lookup.
    void begin_frame();

    // EFB copy-to-texture: the renderer registers the GL texture holding an
    // EFB copy under the guest RAM address the game targeted; a texture stage
    // whose base_addr matches samples that copy directly (guest RAM was never
    // written, decoding it would show garbage).
    void register_efb_texture(uint32_t addr, GLuint tex);
    GLuint find_efb_texture(uint32_t addr) const;

    void clear();

    // Mip levels past 0 that the texture holds (0: base level only).
    int levels(GLuint tex) const;
    // Texture-pack replacements larger than the original: log2 of the scale,
    // added to the sampler's max LOD so the extra mip levels are reachable.
    int lod_shift(GLuint tex) const;

private:
    TextureCache() = default;

    // Texel source: the draw-done snapshot (tex_snap.h) when one covers the
    // range, else guest RAM.
    const uint8_t* src_ptr(CPUContext& ctx, uint32_t addr, uint32_t n);
    std::shared_ptr<const std::vector<uint8_t>> snap_;
    uint32_t snap_base_ = 0;

    GLuint get_texture_uncached(CPUContext& ctx, const gx::TexStage& stage);

    // Per-frame memo of resolved textures (written with Nemotron Ultra):
    // get_texture runs for every stage at every batch start, and hashing the
    // texel data and palette each time took 17% of the render thread in the
    // menus. An entry is valid only for the current generation (bumped per
    // frame and on clear()) and, for paletted formats, the current TLUT load
    // count.
    struct MemoEntry {
        uint32_t base_addr, size_key, tlut_key, tlut_gen, gen;
        GLuint tex;
    };
    static constexpr uint32_t kMemoSize = 1024;
    MemoEntry memo[kMemoSize] = {};
    uint32_t memo_gen = 1;

    std::unordered_map<TextureKey, GLuint, TextureKeyHash> cache;
    std::unordered_map<TextureKey, GLuint, TextureKeyHash> replaced;  // texture pack
    // Streaming textures (video frames rewritten in place every frame) get a
    // new data hash each time. Each address/size/format "slot" keeps its two
    // most recent contents; a third recycles the older GL texture instead of
    // allocating a new one, so a video no longer fills the cache and forces
    // a full clear (and re-decode of every other texture) every few seconds.
    struct Slot {
        TextureKey keys[2];
        int count = 0;
    };
    std::unordered_map<TextureKey, Slot, TextureKeyHash> slots;
    std::vector<uint8_t> i8_scratch;
    std::unordered_map<uint32_t, GLuint> efb_textures;

public:
    Image decode_texture(CPUContext& ctx, const gx::TexStage& stage);

    void decode_i4(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out);
    void decode_i8(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out);
    void decode_ia4(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out);
    void decode_ia8(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out);
    void decode_rgb565(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out);
    void decode_rgb5a3(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out);
    void decode_rgba8(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out);
    void decode_cmpr(CPUContext& ctx, uint32_t addr, uint32_t width, uint32_t height, Color* out);
    void decode_paletted(CPUContext& ctx, const gx::TexStage& stage, Color* out);
private:
};

uint32_t texture_data_size(uint32_t width, uint32_t height, uint32_t format);

} 
