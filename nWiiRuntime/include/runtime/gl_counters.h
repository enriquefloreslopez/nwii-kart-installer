// gl_counters.h
#pragma once

#include <cstdint>

namespace nwii::glc {

struct Counters {
    uint32_t fbo_binds;
    uint32_t blits;
    uint32_t programs;
    uint32_t tex_uploads;
    uint32_t tex_upload_kb;
    uint32_t clears;
    uint32_t draws;
    uint32_t copytex;
    uint32_t reinterp, convert, efbcopy, dispcopy;  // renderer paths
};

extern Counters g;

void frame_end();

} // namespace nwii::glc

#define GLC_BINDFB(t, f) \
    (++::nwii::glc::g.fbo_binds, glBindFramebuffer((t), (f)))

#define GLC_BLITFB(srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter) \
    (++::nwii::glc::g.blits, glBlitFramebuffer((srcX0), (srcY0), (srcX1), (srcY1), (dstX0), (dstY0), (dstX1), (dstY1), (mask), (filter)))

#define GLC_USE_PROGRAM(p) \
    (++::nwii::glc::g.programs, glUseProgram((p)))

#define GLC_TEX_IMAGE_2D(target, level, internalformat, width, height, border, format, type, pixels) \
    [&]() { \
        auto _w = (width); \
        auto _h = (height); \
        ++::nwii::glc::g.tex_uploads; \
        ::nwii::glc::g.tex_upload_kb += static_cast<uint32_t>((uint64_t)(_w) * (_h) * 4 / 1024); \
        glTexImage2D((target), (level), (internalformat), _w, _h, (border), (format), (type), (pixels)); \
    }()

#define GLC_TEX_SUB_IMAGE_2D(target, level, xoffset, yoffset, width, height, format, type, pixels) \
    [&]() { \
        auto _w = (width); \
        auto _h = (height); \
        ++::nwii::glc::g.tex_uploads; \
        ::nwii::glc::g.tex_upload_kb += static_cast<uint32_t>((uint64_t)(_w) * (_h) * 4 / 1024); \
        glTexSubImage2D((target), (level), (xoffset), (yoffset), _w, _h, (format), (type), (pixels)); \
    }()

#define GLC_COMPRESSED_TEX_IMAGE_2D(target, level, internalformat, width, height, border, imageSize, data) \
    [&]() { \
        auto _sz = (imageSize); \
        ++::nwii::glc::g.tex_uploads; \
        ::nwii::glc::g.tex_upload_kb += static_cast<uint32_t>((uint64_t)(_sz) / 1024); \
        glCompressedTexImage2D((target), (level), (internalformat), (width), (height), (border), _sz, (data)); \
    }()

#define GLC_CLEAR(m) \
    (++::nwii::glc::g.clears, glClear((m)))

#define GLC_DRAW_ARRAYS(mode, first, count) \
    (++::nwii::glc::g.draws, glDrawArrays((mode), (first), (count)))

#define GLC_COPY_TEX_SUB_IMAGE_2D(target, level, xoffset, yoffset, x, y, width, height) \
    (++::nwii::glc::g.copytex, glCopyTexSubImage2D((target), (level), (xoffset), (yoffset), (x), (y), (width), (height)))
