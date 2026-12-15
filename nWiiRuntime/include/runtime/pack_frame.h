#ifndef RUNTIME_PACK_FRAME_H
#define RUNTIME_PACK_FRAME_H

#include <vector>
#include <cstdint>

namespace nwii::runtime::gx {

struct GXCommand;  // runtime/gx_command.h

// One frame's vertices packed ahead of the render thread (renderer_gl.cpp).
// off/layout per command index; off is UINT32_MAX for non-draws.

struct PackedFrame {
    std::vector<uint8_t> bytes;
    std::vector<uint32_t> off;
    std::vector<uint8_t> layout;
};

void PackFrame(const std::vector<GXCommand> &frame, PackedFrame &out);

} // namespace nwii::runtime::gx

#endif // RUNTIME_PACK_FRAME_H
