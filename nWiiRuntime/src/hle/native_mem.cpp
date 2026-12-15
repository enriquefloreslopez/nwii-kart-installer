#include "runtime/cpu_context.h"
#include <cstring>

using namespace nwii::runtime;

// Native memory and data-cache helpers of the SDK runtime. The recompiled
// versions copy one byte per loop iteration (Metrowerks memcpy and
// __fill_mem) or walk the range 32 bytes at a time issuing cache
// instructions that do nothing here, as guest memory is plain host memory.
// Together they were ~3% of the game thread in races.
namespace {

// Host pointer for [addr, addr + n) when the whole range is plain memory
// (no hardware registers, not the address-0xC special case), else null.
uint8_t* plain_range(CPUContext& ctx, uint32_t addr, uint32_t n) {
    if (!kNoWatch && g_watch_addr) return nullptr;
    const uint32_t p = addr & 0x3FFFFFFFu;
    if (n > MMU::kSpace - p) return nullptr;
    const uint32_t end = p + n;
    if (p < 0x0E000000u && end > 0x0C000000u) return nullptr;
    if (p <= 0xCu && end > 0xCu) return nullptr;
    return ctx.mmu.base_ + p;
}

} // namespace

extern "C" {

// void* memcpy(void* dst, const void* src, size_t n); copies backwards when
// the source is below the destination, so overlapping moves work.
void MemcpyNative(CPUContext& ctx) {
    const uint32_t dst = ctx.gpr[3], src = ctx.gpr[4], n = ctx.gpr[5];
    if (n == 0) return;
    uint8_t* d = plain_range(ctx, dst, n);
    uint8_t* s = plain_range(ctx, src, n);
    if (d && s) {
        std::memmove(d, s, n);
        return;
    }
    if (src < dst) {
        for (uint32_t i = n; i-- > 0;) ctx.mmu.write8(dst + i, ctx.mmu.read8(src + i));
    } else {
        for (uint32_t i = 0; i < n; ++i) ctx.mmu.write8(dst + i, ctx.mmu.read8(src + i));
    }
}

// void __fill_mem(void* dst, int value, size_t n) (behind memset).
void FillMemNative(CPUContext& ctx) {
    const uint32_t dst = ctx.gpr[3], n = ctx.gpr[5];
    const uint8_t v = uint8_t(ctx.gpr[4]);
    if (n == 0) return;
    if (uint8_t* d = plain_range(ctx, dst, n)) {
        std::memset(d, v, n);
        return;
    }
    for (uint32_t i = 0; i < n; ++i) ctx.mmu.write8(dst + i, v);
}

// DCFlushRange, DCInvalidateRange, DCStoreRange and their NoSync forms.
void DCRangeNative(CPUContext&) {}

}
