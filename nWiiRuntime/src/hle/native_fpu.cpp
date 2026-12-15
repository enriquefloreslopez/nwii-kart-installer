// Floating-point register ownership across guest thread switches.
//
// The Wii OS switches FPU state lazily: OSSetCurrentContext clears MSR[FP]
// unless the new context already owns the FPU (__OSFPUContext, 0x800000D8),
// and the first FP instruction of the new thread raises the FP-unavailable
// exception, whose handler (OSSwitchFPUContext) saves the registers into the
// previous owner and loads them from the current context. Recompiled code
// never raises that exception, so without this every thread kept the
// registers of whichever thread ran before it: Mario Kart Wii froze in
// GXSetFog's normalisation loop (`while (B > 1.0) B *= 0.5`) with another
// thread's values in f0/f1.
//
// This replaces OSSetCurrentContext and performs the same switch eagerly:
// the outgoing owner's registers are saved (marking it OS_CONTEXT_STATE_
// FPSAVED, as __OSSaveFPUContext does) and the new context's registers are
// loaded if it has saved ones. The new context then owns the FPU, so the
// original's "owner" branch (set MSR[FP] in SRR1 and MSR) always applies.

#include "runtime/cpu_context.h"
#include <cstdint>
#include <cstring>

using nwii::runtime::CPUContext;

namespace {

constexpr uint32_t kCurrentContext = 0x800000D4;
constexpr uint32_t kCurrentContextPhys = 0x800000C0;
constexpr uint32_t kFpuContext = 0x800000D8;
constexpr uint32_t kFpr = 0x90;       // f0-f31, 8 bytes each
constexpr uint32_t kFpscr = 0x194;    // low word of the FPSCR slot at 0x190
constexpr uint32_t kSrr1 = 0x19C;
constexpr uint32_t kState = 0x1A2;    // u16; bit 0 = FPU registers saved
constexpr uint32_t kPs1 = 0x1C8;      // paired-single second halves
constexpr uint16_t kStateFpSaved = 0x0001;
constexpr uint32_t kMsrFp = 0x2000;
constexpr uint32_t kMsrRi = 0x0002;

void save_fpu(CPUContext& ctx, uint32_t c) {
    ctx.mmu.write32(c + kFpscr - 4, 0);
    ctx.mmu.write32(c + kFpscr, ctx.fpscr);
    for (int i = 0; i < 32; ++i) {
        uint64_t d;
        std::memcpy(&d, &ctx.fpr[i], 8);
        ctx.mmu.write64(c + kFpr + i * 8, d);
        std::memcpy(&d, &ctx.ps1[i], 8);
        ctx.mmu.write64(c + kPs1 + i * 8, d);
    }
    ctx.mmu.write16(c + kState, ctx.mmu.read16(c + kState) | kStateFpSaved);
}

void load_fpu(CPUContext& ctx, uint32_t c) {
    if ((ctx.mmu.read16(c + kState) & kStateFpSaved) == 0)
        return;
    ctx.fpscr = ctx.mmu.read32(c + kFpscr);
    for (int i = 0; i < 32; ++i) {
        uint64_t d = ctx.mmu.read64(c + kFpr + i * 8);
        std::memcpy(&ctx.fpr[i], &d, 8);
        d = ctx.mmu.read64(c + kPs1 + i * 8);
        std::memcpy(&ctx.ps1[i], &d, 8);
    }
}

}

extern "C" void OSSetCurrentContextNative(CPUContext& ctx) {
    const uint32_t context = ctx.gpr[3];
    ctx.mmu.write32(kCurrentContext, context);
    ctx.mmu.write32(kCurrentContextPhys, context & 0x3FFFFFFF);

    const uint32_t owner = ctx.mmu.read32(kFpuContext);
    if (owner != context) {
        if (owner != 0)
            save_fpu(ctx, owner);
        if (context != 0)
            load_fpu(ctx, context);
        ctx.mmu.write32(kFpuContext, context);
    }

    if (context != 0)
        ctx.mmu.write32(context + kSrr1, ctx.mmu.read32(context + kSrr1) | kMsrFp);
    ctx.msr |= kMsrFp | kMsrRi;
}
