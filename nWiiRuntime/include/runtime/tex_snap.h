// Texture snapshots for render-to-texture passes (gx.cpp).
//
// The renderer reads texels from guest RAM a frame or more after the game
// issued the draw. RFL (Mii faces) draws its eye, eyebrow and mouth textures
// into the EFB, copies the result to a texture, waits for GXDrawDone and
// frees the part textures at once -- the heap clears them -- so the renderer
// found zeros and the Mii faces had no features. When a draw-done follows an
// EFB copy of 64x64 to 256x256 texels, the textures loaded since the previous
// draw-done are copied out (game thread, before it can free them) and the
// texture cache decodes from that copy for a short while.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace nwii::texsnap {

extern std::atomic<int> g_count;  // live snapshots (0: nothing to look up)

std::shared_ptr<const std::vector<uint8_t>> FindImpl(uint32_t paddr, uint32_t size);

// Bytes of [paddr, paddr + size) as they were at the draw-done, or null.
inline std::shared_ptr<const std::vector<uint8_t>> Find(uint32_t paddr, uint32_t size) {
    if (g_count.load(std::memory_order_relaxed) == 0) return nullptr;
    return FindImpl(paddr, size);
}

// Game thread: every BP register write the game puts in the FIFO.
void NoteBP(uint32_t reg, uint32_t val);

}  // namespace nwii::texsnap
