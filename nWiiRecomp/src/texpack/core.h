// Texture pack generator: shared pieces (archives, GX decode, images, Pillow-
// compatible resampling). C++ port of tools/texpack/{u8,upscale,texpack}.py and
// local/texwork/upscale3d.py; the pack is derived from the user's own disc on
// the device, nothing of the game is embedded here.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nwii::tex {

// ---------------------------------------------------------------- archives
// Yaz0 (returns the input unchanged when it has no Yaz0 header, as u8.py).
bool yaz0(const std::vector<uint8_t>& in, std::vector<uint8_t>& out);

struct U8Member {
    std::string path;  // "/dir/name", as u8.py
    size_t off = 0, size = 0;
};
// Files of a U8 archive in node order. False when not a U8 archive.
bool u8_list(const std::vector<uint8_t>& d, std::vector<U8Member>& out);

// GX texture formats: block w, block h, bits per pixel.
bool gx_known(int fmt);
size_t gx_data_size(int w, int h, int fmt);
bool gx_decodable(int fmt);  // I4..RGBA8, CMPR (not the palette formats)
uint64_t fnv64(const uint8_t* p, size_t n);  // = texpack_hash in the runtime

struct Level {
    int w = 0, h = 0;
    const uint8_t* raw = nullptr;
    size_t size = 0;
};
struct TexRef {
    std::string name;  // TEX0 name (BRRES) or ""
    int w = 0, h = 0, fmt = 0, nimg = 1;
    const uint8_t* raw = nullptr;  // level 0
    size_t size = 0;
    std::vector<Level> levels;
};
// upscale3d.py iter_tex0 (with names and mip levels).
void brres_tex0_race(const uint8_t* d, size_t n, std::vector<TexRef>& out);
// upscale.py iter_brres_tex0 (UI pass: level 0 only, two offset guesses).
void brres_tex0_ui(const uint8_t* d, size_t n, std::vector<TexRef>& out);
// upscale.py tpl_images (bounds-checked).
void tpl_images(const uint8_t* d, size_t n, std::vector<TexRef>& out);

// GX texels to RGBA8 (row-major, w*h*4).
std::vector<uint8_t> gx_decode(const uint8_t* raw, int w, int h, int fmt);

// ---------------------------------------------------------------- images
// Interleaved float image (c channels).
struct Img {
    int w = 0, h = 0, c = 0;
    std::vector<float> d;
    Img() = default;
    Img(int w_, int h_, int c_, float v = 0.f) : w(w_), h(h_), c(c_), d(size_t(w_) * h_ * c_, v) {}
    float* px(int x, int y) { return d.data() + (size_t(y) * w + x) * c; }
    const float* px(int x, int y) const { return d.data() + (size_t(y) * w + x) * c; }
};

// Pillow (Resample.c) resampling, same coefficients and passes.
enum class Filter { Bilinear, Lanczos };
// Image.fromarray(float32, 'F').resize(): every channel independently.
Img pil_resize_f(const Img& in, int nw, int nh, Filter f);
// 8-bit modes ('L', 'RGB'): fixed-point coefficients, 8-bit intermediate.
std::vector<uint8_t> pil_resize_u8(const uint8_t* in, int w, int h, int c, int nw, int nh, Filter f);
// RGBA resize as Pillow does it (premultiply to RGBa, resize, unpremultiply).
std::vector<uint8_t> pil_resize_rgba(const uint8_t* in, int w, int h, int nw, int nh, Filter f);

// Python round() (half to even) of a double.
int pyround(double v);

}  // namespace nwii::tex
