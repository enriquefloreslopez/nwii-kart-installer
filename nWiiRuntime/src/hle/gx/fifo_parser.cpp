#include "runtime/env.h"
#include <iostream>
#include <vector>
#include "runtime/gx/fifo_parser.h"
#include "runtime/gx_state.h"
#include "runtime/cpu_context.h"
#include "runtime/hw/hw.h"
#include "runtime/config.h"
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <memory>

namespace {
// Per-thread free list for the shared DrawRaw snapshots (one per draw, about
// 120k a second in races): malloc/free were ~17% of the GX thread. Blocks
// freed on another thread join that thread's list, so this needs no lock.
struct RawBlock { RawBlock* next; };
template <class T>
struct RawPoolAlloc {
    using value_type = T;
    RawPoolAlloc() = default;
    template <class U> RawPoolAlloc(const RawPoolAlloc<U>&) {}
    static RawBlock*& head() { static thread_local RawBlock* h = nullptr; return h; }
    static size_t& count() { static thread_local size_t n = 0; return n; }
    T* allocate(size_t n) {
        if (n == 1 && head()) {
            RawBlock* b = head();
            head() = b->next;
            --count();
            return reinterpret_cast<T*>(b);
        }
        return static_cast<T*>(::operator new(n * sizeof(T) < sizeof(RawBlock) ? sizeof(RawBlock) : n * sizeof(T)));
    }
    void deallocate(T* p, size_t n) {
        if (n == 1 && count() < 65536) {
            RawBlock* b = reinterpret_cast<RawBlock*>(p);
            b->next = head();
            head() = b;
            ++count();
            return;
        }
        ::operator delete(p);
    }
    template <class U> bool operator==(const RawPoolAlloc<U>&) const { return true; }
    template <class U> bool operator!=(const RawPoolAlloc<U>&) const { return false; }
};
template <class... A>
std::shared_ptr<nwii::runtime::gx::DrawRaw> NewDrawRaw(A&&... a) {
    return std::allocate_shared<nwii::runtime::gx::DrawRaw>(
        RawPoolAlloc<nwii::runtime::gx::DrawRaw>(), std::forward<A>(a)...);
}
} // namespace

namespace nwii::runtime { extern bool g_pe_early_signal; }
namespace nwii::runtime {
extern uint64_t g_parse_ring_base;
std::shared_ptr<const std::vector<uint8_t>> GX_CaptureFetch(uint64_t pos, uint32_t addr, uint32_t size);
}
namespace nwii::runtime {
    extern MMU* g_mmu;
}

namespace nwii::runtime::gx {

extern GXState g_state;
// Per-draw and per-display-list timing for [GXPROF] (two clock reads per
// draw, ~2% of the render thread on the tablet): only with NWII_GXPROF=1.
static const bool g_gxprof_on = NWII_GETENV("NWII_GXPROF") != nullptr;
// Set when the parser runs on its own thread (gx.cpp), ahead of the renderer:
// the parser then keeps its own copy of the BP registers instead of writing
// the renderer's g_state.bp.
bool g_gx_pipelined = false;
// BP registers as of the parse position (masked writes merge into these).
static uint32_t g_parse_bp[256] = {};

// NWII_SKINDBG state (declared early so ParseCP/ParseBP in the anonymous
// namespace can reference it).
// Parse-time shadow of the XF matrix memory: matrix loads (direct 0x10 and
// indexed 0x20-0x38) are applied here as the stream is parsed, so each draw
// can snapshot the matrix that is current at its point in the stream — before
// the renderer applies later loads over the same slot.
static float g_parse_posmtx[256] = {0};
static float g_parse_nrmmtx[96] = {0};
// Set when either bank changes; the next skinned draw then takes a new
// shared snapshot of both (s_bank_snap).
static bool s_bank_dirty = true;
static std::shared_ptr<const float> s_bank_snap;
// The shared buffer ParseStream is reading, if any (draws alias into it).
static const std::shared_ptr<const std::vector<uint8_t>>* s_cur_owner = nullptr;
struct OwnerScope {
    const std::shared_ptr<const std::vector<uint8_t>>* prev;
    explicit OwnerScope(const std::shared_ptr<const std::vector<uint8_t>>& o)
        : prev(s_cur_owner) { s_cur_owner = &o; }
    ~OwnerScope() { s_cur_owner = prev; }
};
// Parse-time shadow of the XF registers (0x1000-0x10FF). The renderer only
// applies XF writes after the whole frame is parsed, so g_state.xf at parse
// time still holds the previous frame's last state (usually the unlit HUD):
// deciding "is this draw lit?" from it skipped the normals of every lit
// model, and characters, karts and statues rendered black.
static uint32_t g_parse_xf[256] = {0};

static void ParseApplyMatrixWrite(uint32_t xf_addr, const FloatPayload& payload) {
    for (size_t i = 0; i < payload.size(); ++i) {
        uint32_t a = xf_addr + (uint32_t)i;
        if (a < 256) { g_parse_posmtx[a] = payload[i]; s_bank_dirty = true; }
        else if (a >= 0x400 && a < 0x400 + 96) { g_parse_nrmmtx[a - 0x400] = payload[i]; s_bank_dirty = true; }
        else if (a >= 0x1000 && a < 0x1100) std::memcpy(&g_parse_xf[a - 0x1000], &payload[i], 4);
    }
}

// Whether a draw needs its normals: a lit colour/alpha channel, or a texgen
// that reads the normal (environment maps).
static bool ParseNeedNormal(int num_texgens) {
    if (((g_parse_xf[0x00E] | g_parse_xf[0x00F] | g_parse_xf[0x010] | g_parse_xf[0x011]) >> 1) & 1)
        return true;
    for (int t = 0; t < num_texgens && t < 8; t++) {
        const uint32_t src = (g_parse_xf[0x040 + t] >> 7) & 0x1F;
        if (src == 1 || src == 3 || src == 4) return true;
    }
    return false;
}

static bool g_skindbg = false;
static uint64_t g_skin_loaded_rows = 0;
static uint64_t g_skin_used_rows = 0;
static uint64_t g_skin_used_missing = 0;
static uint64_t g_skin_draws_total = 0, g_skin_draws_pmidx = 0, g_skin_defnz = 0, g_skin_snapped = 0;

namespace {
    inline bool gx_trace() {
        static bool t = NWII_GETENV("NWII_GXTRACE") != nullptr;
        return t;
    }

    inline uint32_t Read24(const std::vector<uint8_t>& fifo, size_t offset) {
        return (fifo[offset] << 16) | (fifo[offset+1] << 8) | fifo[offset+2];
    }

    inline uint32_t Read32(const std::vector<uint8_t>& fifo, size_t offset) {
        return (fifo[offset] << 24) | (fifo[offset+1] << 16) | (fifo[offset+2] << 8) | fifo[offset+3];
    }

    void ApplyBPRegisterImpl(uint8_t reg, uint32_t val);

    void ParseBP(uint8_t reg, uint32_t val) {

        
        
        // Draw done and draw sync tokens are normally raised by the CPU-side
        // FIFO writer (gx.cpp, g_pe_early_signal); here only as a fallback.
        if (::nwii::runtime::g_pe_early_signal) {
        } else if (reg == 0x45 && (val & 0xF) == 2) {
            nwii::runtime::hw::pe_signal_finish();
        } else if (reg == 0x47) {
            nwii::runtime::hw::pe_signal_token(val & 0xFFFF, false);
        } else if (reg == 0x48) {
            nwii::runtime::hw::pe_signal_token(val & 0xFFFF, true);
        }

        
        // from the wrong state is cached for the rest of the run. Dolphin's

        // time. NWII_NOSEED=1 takes the Dolphin behaviour.
        static const bool no_seed = NWII_GETENV("NWII_NOSEED") != nullptr;
        g_parse_bp[reg] = val;
        if (!no_seed && !g_gx_pipelined)
            g_state.bp[reg] = val;
    }

    void ApplyBPRegisterImpl(uint8_t reg, uint32_t val) {
        g_state.bp[reg] = val;
        if (reg == 0x00) {
            g_state.numTexGens = (val & 0xF);
            g_state.numChans = ((val >> 4) & 0x7);
            g_state.numTevStages = ((val >> 10) & 0xF) + 1;
            g_state.cullMode = (val >> 14) & 3;
        } else if (reg >= 0xE0 && reg <= 0xE7) {
            const int pair = (reg - 0xE0) / 2;
            const bool konst = (val >> 23) & 1;
            if (reg & 1)
                (konst ? g_state.tevKonstBG : g_state.tevColorBG)[pair] = val;
            else
                (konst ? g_state.tevKonstRA : g_state.tevColorRA)[pair] = val;
        } else if (reg >= 0x28 && reg <= 0x2F) {

            
            int stage = (reg - 0x28) * 2;
            for (int half = 0; half < 2; ++half) {
                uint32_t f = val >> (half * 12);
                auto& s = g_state.tevStages[stage + half];
                bool enabled = (f >> 6) & 1;
                s.texMap = enabled ? (uint8_t)(f & 0x7) : 0xFF;
                s.texCoord = (f >> 3) & 0x7;
                s.colorChan = (f >> 7) & 0x7;
            }
        } else if (reg >= 0xC0 && reg <= 0xDF) {
            
            // Layout per Dolphin BPMemory TevStageCombiner — the inputs are

            
            int stage = (reg - 0xC0) / 2;
            auto& s = g_state.tevStages[stage];
            if (((reg - 0xC0) & 1) == 0) { 
                s.colorInD    = val & 0xF;
                s.colorInC    = (val >> 4) & 0xF;
                s.colorInB    = (val >> 8) & 0xF;
                s.colorInA    = (val >> 12) & 0xF;
                s.colorBias   = (val >> 16) & 0x3;
                s.colorOp     = (val >> 18) & 0x1;
                s.colorClamp  = (val >> 19) & 0x1;
                s.colorScale  = (val >> 20) & 0x3;
                s.colorRegId  = (val >> 22) & 0x3;
            } else {                       
                s.alphaInD    = (val >> 4) & 0x7;
                s.alphaInC    = (val >> 7) & 0x7;
                s.alphaInB    = (val >> 10) & 0x7;
                s.alphaInA    = (val >> 13) & 0x7;
                s.alphaBias   = (val >> 16) & 0x3;
                s.alphaOp     = (val >> 18) & 0x1;
                s.alphaClamp  = (val >> 19) & 0x1;
                s.alphaScale  = (val >> 20) & 0x3;
                s.alphaRegId  = (val >> 22) & 0x3;
            }
        } else if ((reg >= 0x80 && reg <= 0x87) || (reg >= 0xA0 && reg <= 0xA7)) {
            // TX_SETMODE0 (0x80-0x83 / 0xA0-0xA3) and TX_SETMODE1 (0x84-0x87 /
            // 0xA4-0xA7): sampler state, applied by the renderer at bind time.
            const int base = reg >= 0xA0 ? 0xA0 : 0x80;
            const int idx = (reg - base) % 4 + (base == 0xA0 ? 4 : 0);
            if ((reg - base) < 4) g_state.texStages[idx].mode0 = val & 0xFFFFFF;
            else g_state.texStages[idx].mode1 = val & 0xFFFFFF;
        } else if ((reg >= 0x88 && reg <= 0x8B) || (reg >= 0xA8 && reg <= 0xAB)) {
            
            // 10-19, format bits 20-23 (Dolphin BPMemory TexImage0).
            int idx = (reg >= 0x88 && reg <= 0x8B) ? (reg - 0x88) : (reg - 0xA8 + 4);
            if (idx < (int)g_state.texStages.size()) {
                g_state.texStages[idx].width  = ((val >>  0) & 0x3FF) + 1;
                g_state.texStages[idx].height = ((val >> 10) & 0x3FF) + 1;
                g_state.texStages[idx].format = (val >> 20) & 0xF;
            }
        } else if ((reg >= 0x94 && reg <= 0x97) || (reg >= 0xB4 && reg <= 0xB7)) {
            
            int idx = (reg >= 0x94 && reg <= 0x97) ? (reg - 0x94) : (reg - 0xB4 + 4);
            if (idx < (int)g_state.texStages.size()) {
                g_state.texStages[idx].base_addr = (val & 0xFFFFFF) << 5;
            }
        } else if ((reg >= 0x98 && reg <= 0x9F) || (reg >= 0xB8 && reg <= 0xBF)) {

            int idx = (reg >= 0x98 && reg <= 0x9F) ? (reg - 0x98) : (reg - 0xB8 + 4);
            if (idx < (int)g_state.texStages.size()) {
                g_state.texStages[idx].tlut_offset = (val & 0x3FF) << 9;
                g_state.texStages[idx].tlut_format = (val >> 10) & 0x3;
            }
        } else if (reg == 0x64) {

            // (Dolphin names Wind Waker and Double Dash; MP7 does it too, which

            uint32_t addr = (val & 0xFFFFFF) << 5;
            if (nwii::runtime::Config::get().platform ==
                nwii::runtime::Platform::GameCube)
                addr &= 0x01FFFFFF;
            g_state.tlutSrcAddr = addr;
        } else if (reg == 0x65) {
            ++g_tlut_generation;

            uint32_t dst = (val & 0x3FF) << 9;
            uint32_t bytes = ((val >> 10) & 0x7FF) * 32;
            if (nwii::runtime::g_mmu && dst + bytes <= sizeof(g_state.tlutMem)) {
                if (const uint8_t* p =
                        nwii::runtime::g_mmu->get_ptr(g_state.tlutSrcAddr)) {
                    std::memcpy(&g_state.tlutMem[dst], p, bytes);
                } else {
                    for (uint32_t i = 0; i < bytes; i++)
                        g_state.tlutMem[dst + i] =
                            nwii::runtime::g_mmu->read8(g_state.tlutSrcAddr + i);
                }
            }
        } else if (reg == 0x40) {
            g_state.zMode.enable  = (val >> 0) & 1;
            g_state.zMode.func    = (val >> 1) & 7;
            g_state.zMode.update  = (val >> 4) & 1;
        } else if (reg == 0xF3) {

            g_state.alphaTest.ref0  = val & 0xFF;
            g_state.alphaTest.ref1  = (val >> 8) & 0xFF;
            g_state.alphaTest.comp0 = (val >> 16) & 0x7;
            g_state.alphaTest.comp1 = (val >> 19) & 0x7;
            g_state.alphaTest.logic = (val >> 22) & 0x3;
        } else if (reg == 0x4F) {
            g_state.clearAR = val & 0xFFFF; 
        } else if (reg == 0x50) {
            g_state.clearGB = val & 0xFFFF; 
        } else if (reg == 0x49) { 
            g_state.efbSrcX = val & 0x3FF;
            g_state.efbSrcY = (val >> 10) & 0x3FF;
        } else if (reg == 0x4A) { 
            g_state.efbW = (val & 0x3FF) + 1;
            g_state.efbH = ((val >> 10) & 0x3FF) + 1;
        } else if (reg == 0x4B) { 
            g_state.efbCopyDest = (val & 0xFFFFFF) << 5;
        } else if (reg == 0x4D) { 
            g_state.efbCopyStride = (val & 0x3FF) << 5;
        } else if (reg == 0x52) { 

            if (gx_trace()) {
                printf("[GXTRACE] BP 0x52 PE_COPY_EXECUTE val=0x%08X (bit14=%d bit11=%d)\n",
                       val, (val & 0x4000) != 0, (val & 0x800) != 0);
            }

            
            if (val & 0x4000) {
                g_state.xfbAddr = g_state.efbCopyDest;
                g_state.xfbW = g_state.efbW;
                g_state.xfbH = g_state.efbH;
                g_state.xfbStride = g_state.efbCopyStride
                                        ? g_state.efbCopyStride
                                        : (uint32_t)g_state.efbW * 2;
                g_state.frame_ready = true;
            }
            if (val & 0x800) {
                g_state.pe_clear_pending = true;
            }
            nwii::runtime::hw::pe_signal_finish();
        }
    }

    

    
    void ParseCP(uint8_t reg, uint32_t val) {
        g_state.cp[reg] = val;
        if (g_skindbg && (reg == 0x50 || reg == 0x30 || reg == 0x60)) {
            static uint32_t last50=0xFFFFFFFF, last30=0xFFFFFFFF, last60=0xFFFFFFFF;
            uint32_t* lp = reg==0x50?&last50:(reg==0x30?&last30:&last60);
            if (val != *lp) {
                *lp = val;
                printf("[CPTR] reg=0x%02X val=0x%08X (0x50.bit0/posMatIdx=%d)\n",
                       reg, val, reg==0x50 ? (val & 1) : -1);
            }
        }
        if (reg >= 0xA0 && reg <= 0xAF) {
            g_state.arrayBase[reg - 0xA0] = val & 0x3FFFFFFF;
        } else if (reg >= 0xB0 && reg <= 0xBF) {
            g_state.arrayStride[reg - 0xB0] = val & 0xFF;
        } else if (reg == 0x30) {
            // Matrix index A: pos/normal (bits 0-5), tex0-3 (6-29).
            g_state.defPosMtxIdx = val & 0x3F;
            for (int t = 0; t < 4; t++)
                g_state.defTexMtxIdx[t] = (val >> (6 + t * 6)) & 0x3F;
            static const bool tmdbg = NWII_GETENV("NWII_TEXMTXDBG") != nullptr;
            if (tmdbg) {
                static uint32_t seen = 0;
                for (int t = 0; t < 4; t++) seen |= (1u << g_state.defTexMtxIdx[t]);
                static auto t0 = std::chrono::steady_clock::now();
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now - t0).count() >= 2) {
                    t0 = now;
                    printf("[TEXMTX30] tex0-3 indices:");
                    for (int i = 0; i < 32; i++) if (seen & (1u << i)) printf(" %d", i);
                    printf(" numTexGens=%d\n", g_state.numTexGens);
                    seen = 0;
                }
            }
        } else if (reg == 0x40) {
            // Matrix index B: tex4-7.
            for (int t = 0; t < 4; t++)
                g_state.defTexMtxIdx[4 + t] = (val >> (t * 6)) & 0x3F;
            static const bool tmdbg = NWII_GETENV("NWII_TEXMTXDBG") != nullptr;
            if (tmdbg) {
                static uint32_t seen = 0;
                for (int t = 0; t < 8; t++) seen |= (1u << g_state.defTexMtxIdx[t]);
                static auto t0 = std::chrono::steady_clock::now();
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now - t0).count() >= 2) {
                    t0 = now;
                    printf("[TEXMTX] indices seen:");
                    for (int i = 0; i < 32; i++) if (seen & (1u << i)) printf(" %d", i);
                    printf("\n");
                    seen = 0;
                }
            }
        } else if (reg == 0x50) {

            
            
            for (int i = 0; i < 8; i++) {
                g_state.vat[i].posMatIdx  = (val >> 0) & 1;
                for (int t = 0; t < 8; t++)
                    g_state.vat[i].texMatIdx[t] = (val >> (1 + t)) & 1;
                g_state.vat[i].posMask    = (VtxAttrMask)((val >> 9)  & 3);
                g_state.vat[i].nrmMask    = (VtxAttrMask)((val >> 11) & 3);
                g_state.vat[i].clrMask[0] = (VtxAttrMask)((val >> 13) & 3);
                g_state.vat[i].clrMask[1] = (VtxAttrMask)((val >> 15) & 3);
                g_state.vat[i].nrmIndex3  = ((val >> 31) & 1) != 0;
            }
        } else if (reg == 0x60) {
            
            for (int i = 0; i < 8; i++)
                for (int t = 0; t < 8; t++)
                    g_state.vat[i].texMask[t] = (VtxAttrMask)((val >> (t * 2)) & 3);
        } else if (reg >= 0x70 && reg <= 0x77) {
            
            int i = reg - 0x70;
            g_state.vat[i].posElements  = (val >> 0)  & 1;
            g_state.vat[i].posType      = (VtxAttrType)((val >> 1) & 7);
            g_state.vat[i].posShift     = (val >> 4)  & 0x1F;
            g_state.vat[i].nrmElements  = (val >> 9)  & 1;
            g_state.vat[i].nrmType      = (VtxAttrType)((val >> 10) & 7);
            g_state.vat[i].clrElements[0] = (val >> 13) & 1;
            g_state.vat[i].clrType[0]   = (VtxAttrType)((val >> 14) & 7);
            g_state.vat[i].clrElements[1] = (val >> 17) & 1;
            g_state.vat[i].clrType[1]   = (VtxAttrType)((val >> 18) & 7);
            g_state.vat[i].texElements[0] = (val >> 21) & 1;
            g_state.vat[i].texType[0]   = (VtxAttrType)((val >> 22) & 7);
            g_state.vat[i].texShift[0]  = (val >> 25) & 0x1F;
        } else if (reg >= 0x80 && reg <= 0x87) {
            
            int i = reg - 0x80;
            g_state.vat[i].texElements[1] = (val >> 0)  & 1;
            g_state.vat[i].texType[1]   = (VtxAttrType)((val >> 1) & 7);
            g_state.vat[i].texShift[1]  = (val >> 4)  & 0x1F;
            g_state.vat[i].texElements[2] = (val >> 9)  & 1;
            g_state.vat[i].texType[2]   = (VtxAttrType)((val >> 10) & 7);
            g_state.vat[i].texShift[2]  = (val >> 13) & 0x1F;
            g_state.vat[i].texElements[3] = (val >> 18) & 1;
            g_state.vat[i].texType[3]   = (VtxAttrType)((val >> 19) & 7);
            g_state.vat[i].texShift[3]  = (val >> 22) & 0x1F;
            g_state.vat[i].texElements[4] = (val >> 27) & 1;
            g_state.vat[i].texType[4]   = (VtxAttrType)((val >> 28) & 7);
        } else if (reg >= 0x90 && reg <= 0x97) {
            
            int i = reg - 0x90;
            g_state.vat[i].texShift[4]  = (val >> 0)  & 0x1F;
            g_state.vat[i].texElements[5] = (val >> 5)  & 1;
            g_state.vat[i].texType[5]   = (VtxAttrType)((val >> 6) & 7);
            g_state.vat[i].texShift[5]  = (val >> 9)  & 0x1F;
            g_state.vat[i].texElements[6] = (val >> 14) & 1;
            g_state.vat[i].texType[6]   = (VtxAttrType)((val >> 15) & 7);
            g_state.vat[i].texShift[6]  = (val >> 18) & 0x1F;
            g_state.vat[i].texElements[7] = (val >> 23) & 1;
            g_state.vat[i].texType[7]   = (VtxAttrType)((val >> 24) & 7);
            g_state.vat[i].texShift[7]  = (val >> 27) & 0x1F;
        }
    }

    inline int TypeSize(VtxAttrType type) {
        switch (type) {
            case VtxAttrType::U8: case VtxAttrType::S8: return 1;
            case VtxAttrType::U16: case VtxAttrType::S16: return 2;
            default: return 4; 
        }
    }

    inline float DecodeScalar(const uint8_t* p, VtxAttrType type, uint8_t shift) {
        switch (type) {
            case VtxAttrType::U8:  return (float)p[0] / (float)(1 << shift);
            case VtxAttrType::S8:  return (float)(int8_t)p[0] / (float)(1 << shift);
            case VtxAttrType::U16: return (float)(uint16_t)((p[0] << 8) | p[1]) / (float)(1 << shift);
            case VtxAttrType::S16: return (float)(int16_t)((p[0] << 8) | p[1]) / (float)(1 << shift);
            default: {
                uint32_t v = ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
                float f; std::memcpy(&f, &v, 4); return f;
            }
        }
    }

    

    
    bool ReadVectorAttr(const uint8_t* fifo, size_t& fifo_offset, size_t fifo_size,
                        VtxAttrMask mask, VtxAttrType type, uint8_t shift,
                        uint32_t array_base, uint32_t array_stride, int ncomp, float* out) {
        for (int i = 0; i < ncomp; i++) out[i] = 0.0f;
        if (mask == VtxAttrMask::None) return true;

        int sz = TypeSize(type);
        if (mask == VtxAttrMask::Direct) {
            if (fifo_offset + (size_t)sz * ncomp > fifo_size) return false;
            for (int i = 0; i < ncomp; i++)
                out[i] = DecodeScalar(&fifo[fifo_offset + (size_t)sz * i], type, shift);
            fifo_offset += (size_t)sz * ncomp;
            return true;
        }

        uint32_t index = 0;
        if (mask == VtxAttrMask::Index8) {
            if (fifo_offset + 1 > fifo_size) return false;
            index = fifo[fifo_offset++];
        } else { 
            if (fifo_offset + 2 > fifo_size) return false;
            index = (fifo[fifo_offset] << 8) | fifo[fifo_offset + 1];
            fifo_offset += 2;
        }
        if (!nwii::runtime::g_mmu) return true;
        uint32_t base = array_base + index * array_stride;

        

        const uint8_t* p = nwii::runtime::g_mmu->get_ptr(base);
        if (!p) return true;
        float inv = 1.0f / (float)(1 << shift);
        for (int i = 0; i < ncomp; i++) {
            const uint8_t* q = p + (size_t)sz * i;
            switch (type) {
                case VtxAttrType::U8:  out[i] = (float)q[0] * inv; break;
                case VtxAttrType::S8:  out[i] = (float)(int8_t)q[0] * inv; break;
                case VtxAttrType::U16: out[i] = (float)(uint16_t)((q[0] << 8) | q[1]) * inv; break;
                case VtxAttrType::S16: out[i] = (float)(int16_t)((q[0] << 8) | q[1]) * inv; break;
                default: {
                    uint32_t w = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                                 ((uint32_t)q[2] << 8) | q[3];
                    std::memcpy(&out[i], &w, 4);
                    break;
                }
            }
        }
        return true;
    }

    
    
    int ColorBytes(VtxAttrType clrType) {
        switch ((int)clrType) {
            case 0: case 3: return 2;
            case 1: case 4: return 3;
            default:        return 4; 
        }
    }

    void DecodeColor(const uint8_t* p, VtxAttrType clrType, float out[4]) {
        switch ((int)clrType) {
            case 0: { 
                uint16_t c = (p[0] << 8) | p[1];
                out[0] = ((c >> 11) & 0x1F) / 31.0f;
                out[1] = ((c >> 5) & 0x3F) / 63.0f;
                out[2] = (c & 0x1F) / 31.0f;
                out[3] = 1.0f;
                break;
            }
            case 1: 
            case 2: 
                out[0] = p[0] / 255.0f;
                out[1] = p[1] / 255.0f;
                out[2] = p[2] / 255.0f;
                out[3] = 1.0f;
                break;
            case 3: { 
                uint16_t c = (p[0] << 8) | p[1];
                out[0] = ((c >> 12) & 0xF) / 15.0f;
                out[1] = ((c >> 8) & 0xF) / 15.0f;
                out[2] = ((c >> 4) & 0xF) / 15.0f;
                out[3] = (c & 0xF) / 15.0f;
                break;
            }
            case 4: { 
                uint32_t c = (p[0] << 16) | (p[1] << 8) | p[2];
                out[0] = ((c >> 18) & 0x3F) / 63.0f;
                out[1] = ((c >> 12) & 0x3F) / 63.0f;
                out[2] = ((c >> 6) & 0x3F) / 63.0f;
                out[3] = (c & 0x3F) / 63.0f;
                break;
            }
            default: 
                out[0] = p[0] / 255.0f;
                out[1] = p[1] / 255.0f;
                out[2] = p[2] / 255.0f;
                out[3] = p[3] / 255.0f;
                break;
        }
    }

    
    bool ReadColorAttr(const uint8_t* fifo, size_t& fifo_offset, size_t fifo_size,
                       VtxAttrMask mask, VtxAttrType clrType,
                       uint32_t array_base, uint32_t array_stride, float out[4]) {
        out[0] = out[1] = out[2] = out[3] = 1.0f;
        if (mask == VtxAttrMask::None) return true;

        int nbytes = ColorBytes(clrType);
        if (mask == VtxAttrMask::Direct) {
            if (fifo_offset + (size_t)nbytes > fifo_size) return false;
            DecodeColor(&fifo[fifo_offset], clrType, out);
            fifo_offset += nbytes;
            return true;
        }

        uint32_t index = 0;
        if (mask == VtxAttrMask::Index8) {
            if (fifo_offset + 1 > fifo_size) return false;
            index = fifo[fifo_offset++];
        } else {
            if (fifo_offset + 2 > fifo_size) return false;
            index = (fifo[fifo_offset] << 8) | fifo[fifo_offset + 1];
            fifo_offset += 2;
        }
        if (!nwii::runtime::g_mmu) return true;
        uint32_t base = array_base + index * array_stride;
        const uint8_t* p = nwii::runtime::g_mmu->get_ptr(base);
        if (!p) return true;
        DecodeColor(p, clrType, out);
        return true;
    }
}


uint32_t g_tlut_generation = 0;

void ApplyBPRegister(uint8_t reg, uint32_t val) { ApplyBPRegisterImpl(reg, val); }

static void ParseStream(const std::vector<uint8_t>& fifo, size_t& offset, std::vector<GXCommand>& commands, int depth);
// Copy of a CALL_DL's list taken by the game thread when it wrote the call
// (gx.cpp, write-time captures); ExpandDisplayList takes it once.
static std::shared_ptr<const std::vector<uint8_t>> s_dl_capture;



// Display lists are static geometry the game CALLs every frame; re-parsing
// them dominated the 3D-scene drain (measured 1.3s per 2s). Cache the parsed
// commands keyed by address+content, guarded by a hash of the parser state
// that gets baked into draw snapshots (VAT, arrays, matrix indices, channel
// control) so a state change forces a re-parse. LOAD_INDX payloads are the
// one thing read from RAM at parse time — on a cache hit they are re-read so
// skinning animation stays live. NWII_NODLCACHE=1 disables.
struct DLCacheEntry {
    uint64_t state_hash;
    uint64_t content_hash;
    std::vector<GXCommand> cmds;
};
static std::unordered_map<uint64_t, DLCacheEntry> s_dl_cache;
uint64_t g_prof_dl_hits = 0;
// NWII_SKINDBG report (state declared earlier for ParseCP visibility).
static void skin_report() {
    static auto t0 = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::seconds>(now - t0).count() < 2) return;
    t0 = now;
    printf("[SKIN] loaded rows:");
    for (int i = 0; i < 64; i++) if (g_skin_loaded_rows & (1ull<<i)) printf(" %d", i);
    printf(" | used posMtxIdx:");
    for (int i = 0; i < 64; i++) if (g_skin_used_rows & (1ull<<i)) printf(" %d", i);
    printf(" | used-but-unloaded:");
    for (int i = 0; i < 64; i++) if (g_skin_used_missing & (1ull<<i)) printf(" %d", i);
    printf(" | draws=%llu perVtxIdx=%llu defNonZero=%llu snapped=%llu\n",
           (unsigned long long)g_skin_draws_total,
           (unsigned long long)g_skin_draws_pmidx,
           (unsigned long long)g_skin_defnz,
           (unsigned long long)g_skin_snapped);
    g_skin_loaded_rows = g_skin_used_rows = g_skin_used_missing = 0;
    g_skin_draws_total = g_skin_draws_pmidx = g_skin_defnz = g_skin_snapped = 0;
}

static uint64_t DLStateHash() {
    uint64_t h = 14695981039346656037ull;
    // Vertex formats, matrix indices and array bases/strides. (Leaving the
    // array registers out raised the hit rate to ~20% but replaying, with
    // a refreshed copy per draw, cost more than parsing on the tablet.)
    for (int r = 0x30; r <= 0xBF; ++r) { h ^= g_state.cp[r]; h *= 1099511628211ull; }
    for (int r = 0x00E; r <= 0x011; ++r) { h ^= g_parse_xf[r]; h *= 1099511628211ull; }
    return h;
}

static void ExpandDisplayList(uint32_t addr, uint32_t size,
                              std::vector<GXCommand>& commands, int depth) {
    uint32_t phys = addr & 0x1FFFFFFF;
    // MEM1 (24 MB at 0) or MEM2 (64 MB at 0x10000000). Lists in MEM2 used
    // to be dropped: Mario Kart Wii keeps Mii heads (RFL) and other models
    // there, so their draws never reached the renderer.
    const bool in_mem1 = phys + size <= 0x01800000;
    const bool in_mem2 = phys >= 0x10000000 && phys + size <= 0x14000000;
    static const bool s_dllog = NWII_GETENV("NWII_COPYLOG") != nullptr;
    if (s_dllog) {
        static int n = 0;
        if (n++ < 400)
            printf("[CALLDL] addr=%08X size=%u depth=%d %s\n", addr, size, depth,
                   (in_mem1 || in_mem2) && size && size <= 0x400000 && depth < 4 ? "ok" : "REJECTED");
    }
    if (!nwii::runtime::g_mmu || size == 0 || size > 0x400000 ||
        !(in_mem1 || in_mem2) || depth >= 4)
        return;
    g_prof_dl_calls++;
    g_prof_dl_bytes += size;
    const auto dl0 = g_gxprof_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    static const bool nocache = NWII_GETENV("NWII_NODLCACHE") != nullptr;
    const uint8_t* src = nwii::runtime::g_mmu->get_ptr(0x80000000u | phys);
    // Prefer the copy taken when the game actually made the call -- guest RAM
    // may already hold the next frame's list by the time we get here.
    auto snap = std::move(s_dl_capture);
    s_dl_capture.reset();
    if (!snap) snap = nwii::runtime::GX_DL_Fetch(addr, size);
    if (snap) src = snap->data();

    // The cache is switched off for a while when it hardly ever hits: in a
    // race ~2% of ~16k calls a second hit (the arrays or the matrices
    // differ), and hashing, storing and copying every list cost more than
    // parsing it again.
    static uint32_t s_win_calls = 0, s_win_hits = 0, s_off_left = 0;
    bool use_cache = src && !nocache && depth == 0;
    if (use_cache && s_off_left) {
        --s_off_left;
        use_cache = false;
    }
    if (use_cache && ++s_win_calls == 4096) {
        if (s_win_hits * 10 < s_win_calls) s_off_left = 60000;
        s_win_calls = s_win_hits = 0;
    }
    if (use_cache) {
        // Content hash. NW4R patches material display lists in place (material
        // and TEV colours, animations), so small lists are hashed in full: a
        // sampled hash (stride 512 plus the tail) missed those writes and
        // replayed the first colours forever -- karts and characters stayed
        // black. Only big lists (geometry) are sampled.
        uint64_t ch = 14695981039346656037ull ^ size;
        if (size <= 0x10000) {
            uint32_t i = 0;
            for (; i + 8 <= size; i += 8) {
                uint64_t w;
                std::memcpy(&w, src + i, 8);
                ch ^= w; ch *= 1099511628211ull;
            }
            for (; i < size; i++) { ch ^= src[i]; ch *= 1099511628211ull; }
        } else {
            for (uint32_t i = 0; i < size; i += 512) { ch ^= src[i]; ch *= 1099511628211ull; }
            for (uint32_t i = size - 32; i < size; i++) { ch ^= src[i]; ch *= 1099511628211ull; }
        }
        uint64_t key = ((uint64_t)phys << 23) ^ size;
        uint64_t sh = DLStateHash();
        auto it = s_dl_cache.find(key);
        if (it != s_dl_cache.end() && it->second.state_hash == sh &&
            it->second.content_hash == ch) {
            g_prof_dl_hits++;
            s_win_hits++;
            for (const GXCommand& c0 : it->second.cmds) {
                commands.push_back(c0);
                GXCommand& c = commands.back();
                // Replay parser-state side effects so main-stream commands
                // after the CALL still see the DL's CP/BP writes.
                if (c.type == GXCommandType::CPRegister)
                    ParseCP((uint8_t)c.reg, c.val);
                else if (c.type == GXCommandType::BPRegister) {
                    // A masked write cached with the other bits as they were
                    // when the list was first parsed: merge them again with
                    // today's register (e.g. GXSetZMode's update bit kept by
                    // a later masked write), as the hardware would.
                    static const bool s_nomerge = NWII_GETENV("NWII_NODLMASKFIX") != nullptr;
                    if (c.bp_mask != 0xFFFFFF && !s_nomerge)
                        c.val = (g_parse_bp[(uint8_t)c.reg] & ~c.bp_mask & 0xFFFFFF) |
                                (c.val & c.bp_mask);
                    ParseBP((uint8_t)c.reg, c.val);
                }
                else if (c.type == GXCommandType::XFRegister &&
                         (c.val & 0x80000000u)) {
                    // LOAD_INDX marker: re-read the (possibly animated)
                    // matrix data from guest RAM at today's array base.
                    int array = 12 + ((c.val >> 24) & 0x3);
                    int num = (c.val >> 16) & 0xFF;
                    uint32_t index = c.val & 0xFFFF;
                    uint32_t base = g_state.arrayBase[array] +
                                    index * g_state.arrayStride[array];
                    for (int i = 0; i < num && i < (int)c.payload.size(); i++)
                        c.payload[i] =
                            nwii::runtime::g_mmu->read_f32(base + i * 4);
                    if (c.reg < 256 || (c.reg >= 0x400 && c.reg < 0x460))
                        ParseApplyMatrixWrite(c.reg, c.payload);
                } else if (c.type == GXCommandType::XFRegister) {
                    // Direct matrix/register write cached in the DL: feed the
                    // parse shadow so re-snapshots below stay live.
                    ParseApplyMatrixWrite(c.reg, c.payload);
                }
                if (c.type == GXCommandType::DrawPrimitive && c.raw) {
                    const bool nn = ParseNeedNormal(g_parse_bp[0] & 0xF);
                    const bool arrays_same =
                        std::memcmp(c.raw->arrayBase, g_state.arrayBase, sizeof(c.raw->arrayBase)) == 0 &&
                        std::memcmp(c.raw->arrayStride, g_state.arrayStride, sizeof(c.raw->arrayStride)) == 0;
                    if (c.raw->need_normal != nn || !arrays_same) {
                        // Parsed under other lighting state or other vertex
                        // arrays: refresh a private copy.
                        c.raw = NewDrawRaw(*c.raw);
                        c.raw->need_normal = nn;
                        std::memcpy(c.raw->arrayBase, g_state.arrayBase, sizeof(c.raw->arrayBase));
                        std::memcpy(c.raw->arrayStride, g_state.arrayStride, sizeof(c.raw->arrayStride));
                    }
                }
                if (c.type == GXCommandType::DrawPrimitive && c.raw &&
                           c.raw->have_snap_mtx) {
                    // Re-snapshot the matrix from the current parse shadow so a
                    // cached skinned draw animates instead of freezing at the
                    // pose from when it was first parsed. (raw is shared_ptr;
                    // copy before mutating so the cache entry stays pristine.)
                    c.raw = NewDrawRaw(*c.raw);
                    uint32_t pb = (uint32_t)c.raw->defPosMtxIdx * 4;
                    uint32_t nb = 3u * (c.raw->defPosMtxIdx & 31);
                    if (pb + 12 <= 256 && nb + 9 <= 96) {
                        std::memcpy(c.raw->snap_pos_mtx, &g_parse_posmtx[pb], 12 * sizeof(float));
                        std::memcpy(c.raw->snap_nrm_mtx, &g_parse_nrmmtx[nb], 9 * sizeof(float));
                    }
                }
            }
            if (g_gxprof_on) g_prof_dl_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - dl0).count();
            return;
        }
        // Miss: parse into a local vector so it can be stored.
        std::shared_ptr<const std::vector<uint8_t>> dl =
            std::make_shared<const std::vector<uint8_t>>(src, src + size);
        size_t off = 0;
        std::vector<GXCommand> local;
        {
            OwnerScope own(dl);
            ParseStream(*dl, off, local, depth + 1);
        }
        // Bounded by count and by bytes: while a race loads, the game calls
        // many big lists at new addresses and 512 of them reached hundreds
        // of MB (counted on insert, so replaced entries count twice).
        static size_t s_dl_cache_bytes = 0;
        if (s_dl_cache.size() > 512 || s_dl_cache_bytes > (48u << 20)) {
            s_dl_cache.clear();
            s_dl_cache_bytes = 0;
        }
        s_dl_cache_bytes += size;
        commands.insert(commands.end(), local.begin(), local.end());
        s_dl_cache[key] = {sh, ch, std::move(local)};
        if (g_gxprof_on) g_prof_dl_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - dl0).count();
        return;
    }

    std::shared_ptr<const std::vector<uint8_t>> dl;
    if (snap && snap->size() == size) {
        dl = snap; // the snapshot itself, no copy
    } else {
        auto v = std::make_shared<std::vector<uint8_t>>(size);
        if (src) {
            std::memcpy(v->data(), src, size);
        } else {
            for (uint32_t i = 0; i < size; i++)
                (*v)[i] = nwii::runtime::g_mmu->read8(addr + i);
        }
        dl = std::move(v);
    }
    size_t off = 0;
    {
        OwnerScope own(dl);
        ParseStream(*dl, off, commands, depth + 1);
    }
    if (g_gxprof_on) g_prof_dl_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - dl0).count();
}

// Drain-path profiling counters, reported by ProcessGXFifo's [GXPROF] line.
// The 3D-scene drain still burns seconds somewhere after deferred decode;
// these split the cost by cause instead of guessing.
uint64_t g_prof_draws = 0;        // draws snapshotted
uint64_t g_prof_draw_bytes = 0;   // raw vertex bytes copied
uint64_t g_prof_dl_calls = 0;     // display-list expansions
uint64_t g_prof_dl_bytes = 0;     // display-list bytes copied+parsed
uint64_t g_prof_cmds = 0;         // commands emitted
uint64_t g_prof_unknown = 0;
uint64_t g_prof_dl_us = 0;      // time inside display-list expansion
uint64_t g_prof_snap_us = 0;    // time snapshotting draws
uint64_t g_prof_dl_loadindx = 0; // LOAD_INDX commands seen inside display lists      // unknown-opcode single-byte skips

namespace {
    // Byte width of one attribute in the vertex stream.
    inline size_t AttrBytes(VtxAttrMask mask, VtxAttrType type, int ncomp,
                            bool is_color) {
        switch (mask) {
        case VtxAttrMask::None:    return 0;
        case VtxAttrMask::Index8:  return 1;
        case VtxAttrMask::Index16: return 2;
        default:
            return is_color ? (size_t)ColorBytes(type)
                            : (size_t)TypeSize(type) * ncomp;
        }
    }

    size_t VertexSize(const VATSlot& vat) {
        size_t sz = vat.posMatIdx ? 1 : 0;
        for (int t = 0; t < 8; t++)
            if (vat.texMatIdx[t]) sz++;
        sz += AttrBytes(vat.posMask, vat.posType, vat.posElements ? 3 : 2, false);
        {
            size_t nrm = AttrBytes(vat.nrmMask, vat.nrmType,
                                   vat.nrmElements ? 9 : 3, false);
            // Three indices, not one, when NBT normals come in by index.
            if (vat.nrmIndex3 && vat.nrmElements &&
                (vat.nrmMask == VtxAttrMask::Index8 ||
                 vat.nrmMask == VtxAttrMask::Index16))
                nrm *= 3;
            sz += nrm;
        }
        for (int ci = 0; ci < 2; ci++)
            sz += AttrBytes(vat.clrMask[ci], vat.clrType[ci], 1, true);
        for (int t = 0; t < 8; t++)
            sz += AttrBytes(vat.texMask[t], vat.texType[t],
                            vat.texElements[t] ? 2 : 1, false);
        return sz;
    }
} // namespace

// Vertex arrays of the last rendered frame, reused by the next frame's draws
// so decoding does not allocate and free thousands of arrays per frame.
// Bounded by bytes: each array keeps the largest capacity it ever had, and
// with 16384 arrays and no byte limit the pool grew past 500 MB in heavy
// scenes (the race intro) until Android killed the app.
// Pooled vertex arrays, by capacity class (class k holds capacities in
// [2^k, 2^(k+1))). A draw takes an array of about its size: with one
// unsorted pool every array ended up grown to the largest draw it ever
// served, and two frames of those took ~70 MB (the tablet has 1.8 GB).
static constexpr int kVtxClasses = 13; // up to 4096 vertices
static std::vector<std::vector<VertexData>> s_vtx_pool_cls[kVtxClasses];
static size_t s_vtx_pool_count = 0;
static inline int vtx_class_floor(size_t n) {
    int k = 0;
    while (n > 1) { n >>= 1; ++k; }
    return k;
}
static size_t s_vtx_pool_bytes = 0;
static constexpr size_t kVtxPoolMaxBytes = 32u << 20;
static constexpr size_t kVtxPoolMaxArray = 4096; // vertices

void FifoParser::RecycleVertices(std::vector<GXCommand>& frame) {
    for (auto& c : frame) {
        const size_t cap = c.vertices.capacity();
        if (cap == 0) continue;
        const size_t bytes = cap * sizeof(VertexData);
        if (cap > kVtxPoolMaxArray || s_vtx_pool_count >= 16384 ||
            s_vtx_pool_bytes + bytes > kVtxPoolMaxBytes) {
            std::vector<VertexData>().swap(c.vertices);
            continue;
        }
        c.vertices.clear();
        s_vtx_pool_bytes += bytes;
        ++s_vtx_pool_count;
        s_vtx_pool_cls[vtx_class_floor(cap)].push_back(std::move(c.vertices));
    }
}

static void DecodeDrawRef(GXCommand& c) {
    if (c.type != GXCommandType::DrawPrimitive || !c.raw || !c.vertices.empty())
        return;
    const DrawRaw& r = *c.raw;
    const uint8_t* const buf = r.bytes.get();
    const size_t buf_size = buf ? r.nbytes : 0;
    size_t off = 0;
    {
        // Smallest class that surely fits, or the one below if its array
        // happens to; at most 4x the needed size.
        const size_t n = r.count ? r.count : 1;
        const int lo = vtx_class_floor(n);
        bool got = false;
        for (int k = lo; k < kVtxClasses && k <= lo + 2 && !got; ++k) {
            auto& cls = s_vtx_pool_cls[k];
            if (cls.empty() || cls.back().capacity() < n) continue;
            c.vertices = std::move(cls.back());
            cls.pop_back();
            --s_vtx_pool_count;
            s_vtx_pool_bytes -= c.vertices.capacity() * sizeof(VertexData);
            got = true;
        }
        if (!got) {
            // Round up so the array suits later draws of similar size.
            size_t want = size_t(1) << (lo + (n & (n - 1) ? 1 : 0));
            c.vertices.reserve(want);
        }
    }
    c.vertices.reserve(r.count);
    for (uint32_t i = 0; i < r.count; i++) {
        VertexData vtx;
        vtx.posMtxIdx = r.defPosMtxIdx;
        for (int t = 0; t < 8; t++)
            vtx.texMtxIdx[t] = r.defTexMtxIdx[t];
        if (r.vat.posMatIdx) {
            if (off + 1 > buf_size) return;
            vtx.posMtxIdx = buf[off++];
        }
        if (g_skindbg && vtx.posMtxIdx < 64) {
            g_skin_used_rows |= (1ull << vtx.posMtxIdx);
            if (!(g_skin_loaded_rows & (1ull << vtx.posMtxIdx)))
                g_skin_used_missing |= (1ull << vtx.posMtxIdx);
        }
        for (int t = 0; t < 8; t++) {
            if (r.vat.texMatIdx[t]) {
                if (off + 1 > buf_size) return;
                vtx.texMtxIdx[t] = buf[off++];
            }
        }
        vtx.has_pos = (r.vat.posMask != VtxAttrMask::None);
        // XY positions have z = 0. ReadVectorAttr clears only the components
        // it reads, so z kept the previous vertex's transformed value and
        // grew draw after draw (2D UI depth of -1000 to -300000).
        vtx.pos[2] = 0.0f;
        if (!ReadVectorAttr(buf, off, buf_size, r.vat.posMask, r.vat.posType,
                            r.vat.posShift, r.arrayBase[0], r.arrayStride[0],
                            r.vat.posElements ? 3 : 2, vtx.pos))
            return;
        vtx.raw_pos[0] = vtx.pos[0]; vtx.raw_pos[1] = vtx.pos[1]; vtx.raw_pos[2] = vtx.pos[2];
        // CLR1 and tex1-7 are parsed for stream position only (the renderer
        // uses clr0/tex0). Normals are decoded only for lit draws.
        // Three indices when NBT normals arrive by index: consume the extra two
        // so the stream position stays right even though only the normal is
        // used. Getting this wrong is invisible on this vertex and fatal on
        // every one after it.
        const bool nrm_idx3 =
            r.vat.nrmIndex3 && r.vat.nrmElements &&
            (r.vat.nrmMask == VtxAttrMask::Index8 ||
             r.vat.nrmMask == VtxAttrMask::Index16);
        const size_t nrm_idx_bytes =
            (r.vat.nrmMask == VtxAttrMask::Index16) ? 2 : 1;

        if (r.vat.nrmMask != VtxAttrMask::None && r.need_normal) {
            vtx.has_norm = true;
            float nbt[9];
            // Normals are fixed point with an implied scale (no VAT frac):
            // 6 fraction bits for 8-bit components, 14 for 16-bit. Lighting
            // normalises them anyway, but texgens from the normal (MKWii's
            // sphere-map shading of characters and karts) need unit length.
            const int nt = (int)r.vat.nrmType;
            const int nrm_frac = (nt == 0 || nt == 1) ? 6 : (nt == 2 || nt == 3) ? 14 : 0;
            if (!ReadVectorAttr(buf, off, buf_size, r.vat.nrmMask, r.vat.nrmType,
                                nrm_frac, r.arrayBase[1], r.arrayStride[1],
                                r.vat.nrmElements ? 9 : 3, nbt))
                return;
            if (nrm_idx3) off += 2 * nrm_idx_bytes;
            vtx.norm[0] = nbt[0]; vtx.norm[1] = nbt[1]; vtx.norm[2] = nbt[2];
            vtx.raw_norm[0] = nbt[0]; vtx.raw_norm[1] = nbt[1]; vtx.raw_norm[2] = nbt[2];
        } else {
            off += AttrBytes(r.vat.nrmMask, r.vat.nrmType,
                             r.vat.nrmElements ? 9 : 3, false);
            if (nrm_idx3) off += 2 * nrm_idx_bytes;
        }
        if (r.vat.clrMask[0] != VtxAttrMask::None) {
            float col[4];
            if (!ReadColorAttr(buf, off, buf_size, r.vat.clrMask[0],
                               r.vat.clrType[0], r.arrayBase[2],
                               r.arrayStride[2], col))
                return;
            vtx.has_color = true;
            vtx.color[0] = col[0]; vtx.color[1] = col[1];
            vtx.color[2] = col[2]; vtx.color[3] = col[3];
        }
        off += AttrBytes(r.vat.clrMask[1], r.vat.clrType[1], 1, true);
        // All eight texture coordinates: texgens pick any of them as
        // their source (character eyes and UI masks use tex1+).
        for (int t = 0; t < 8; t++) {
            if (r.vat.texMask[t] == VtxAttrMask::None) continue;
            vtx.has_tex[t] = true;
            vtx.tex[t][1] = 0.0f;
            if (!ReadVectorAttr(buf, off, buf_size, r.vat.texMask[t],
                                r.vat.texType[t], r.vat.texShift[t],
                                r.arrayBase[4 + t], r.arrayStride[4 + t],
                                r.vat.texElements[t] ? 2 : 1, vtx.tex[t]))
                return;
        }
        if (off > buf_size)
            return;

        // Transform by the per-draw matrix snapshot (GX 3x4). Doing it here,
        // with the matrix captured at this draw's stream position, fixes the
        // matrix-swap skinning scramble where a live render-time lookup would
        // use whatever matrix was written last.
        if (r.snap_bank && vtx.has_pos) {
            const uint32_t pb = (uint32_t)vtx.posMtxIdx * 4;
            const uint32_t nb = 3u * (vtx.posMtxIdx & 31);
            if (pb + 12 <= 256 && nb + 9 <= 96) {
                const float* m = r.snap_bank.get() + pb;
                float x = vtx.pos[0], y = vtx.pos[1], z = vtx.pos[2];
                vtx.pos[0] = m[0]*x + m[1]*y + m[2]*z + m[3];
                vtx.pos[1] = m[4]*x + m[5]*y + m[6]*z + m[7];
                vtx.pos[2] = m[8]*x + m[9]*y + m[10]*z + m[11];
                if (vtx.has_norm) {
                    const float* n = r.snap_bank.get() + 256 + nb;
                    float a = vtx.norm[0], b = vtx.norm[1], cc = vtx.norm[2];
                    vtx.norm[0] = n[0]*a + n[1]*b + n[2]*cc;
                    vtx.norm[1] = n[3]*a + n[4]*b + n[5]*cc;
                    vtx.norm[2] = n[6]*a + n[7]*b + n[8]*cc;
                }
                vtx.pre_xf = true;
            }
        } else if (r.have_snap_mtx && vtx.has_pos) {
            const float* m = r.snap_pos_mtx;
            float x = vtx.pos[0], y = vtx.pos[1], z = vtx.pos[2];
            vtx.pos[0] = m[0]*x + m[1]*y + m[2]*z + m[3];
            vtx.pos[1] = m[4]*x + m[5]*y + m[6]*z + m[7];
            vtx.pos[2] = m[8]*x + m[9]*y + m[10]*z + m[11];
            if (vtx.has_norm) {
                const float* n = r.snap_nrm_mtx;
                float a = vtx.norm[0], b = vtx.norm[1], cc = vtx.norm[2];
                vtx.norm[0] = n[0]*a + n[1]*b + n[2]*cc;
                vtx.norm[1] = n[3]*a + n[4]*b + n[5]*cc;
                vtx.norm[2] = n[6]*a + n[7]*b + n[8]*cc;
            }
            vtx.pre_xf = true;
        }
        c.vertices.push_back(vtx);
    }
    c.raw.reset(); // decoded: drop the raw copy
}

// Fast vertex decode (same results as DecodeDrawRef, checked with
// NWII_DECODECHECK=1): the attribute layout is resolved once per draw into
// readers specialised by type and component count, the stream bounds are
// checked once per draw instead of per attribute, and indexed arrays in MEM1/
// MEM2 are read straight from the flat guest mapping. NWII_OLDDECODE=1: old.
namespace {
using RdFn = void (*)(const uint8_t*, float*, float);
template <int T, int N> void RdN(const uint8_t* p, float* o, float inv) {
    for (int i = 0; i < N; i++) {
        if constexpr (T == 0) o[i] = (float)p[i] * inv;
        else if constexpr (T == 1) o[i] = (float)(int8_t)p[i] * inv;
        else if constexpr (T == 2) o[i] = (float)(uint16_t)((p[2 * i] << 8) | p[2 * i + 1]) * inv;
        else if constexpr (T == 3) o[i] = (float)(int16_t)((p[2 * i] << 8) | p[2 * i + 1]) * inv;
        else {
            uint32_t w;
            std::memcpy(&w, p + 4 * i, 4);
            w = __builtin_bswap32(w);
            std::memcpy(&o[i], &w, 4);
        }
    }
}
template <int T> RdFn RdFor(int n) {
    switch (n) {
    case 1: return &RdN<T, 1>;
    case 2: return &RdN<T, 2>;
    case 3: return &RdN<T, 3>;
    default: return &RdN<T, 9>;
    }
}
RdFn PickRd(VtxAttrType t, int n) {
    switch ((int)t) {
    case 0: return RdFor<0>(n);
    case 1: return RdFor<1>(n);
    case 2: return RdFor<2>(n);
    case 3: return RdFor<3>(n);
    default: return RdFor<4>(n);
    }
}
struct VAttr {
    VtxAttrMask mask = VtxAttrMask::None;
    uint8_t n = 0;       // components
    uint8_t bytes = 0;   // direct bytes in the stream
    RdFn fn = nullptr;
    float inv = 1.0f;
    uint32_t vbase = 0, stride = 0;  // guest array base and stride
    uint32_t plo = 0, plim = 0;      // fast physical range [plo, plim)
};
inline void SetupArray(VAttr& a, uint32_t base, uint32_t stride) {
    a.vbase = base;
    a.stride = stride;
    a.plo = a.plim = 0;
    MMU* m = nwii::runtime::g_mmu;
    if (!m || (base & 0xFFFFC000u) == 0xE0000000u) return;
    const uint32_t pa = base & 0x3FFFFFFF;
    // The same ranges get_ptr accepts.
    if (pa < m->mem1.size() - 8) { a.plo = 0; a.plim = (uint32_t)(m->mem1.size() - 8); }
    else if (pa >= 0x10000000u && pa < 0x10000000u + m->mem2.size() - 8) {
        a.plo = 0x10000000u; a.plim = 0x10000000u + (uint32_t)(m->mem2.size() - 8);
    }
}
inline const uint8_t* ArrayPtr(const VAttr& a, uint32_t idx) {
    const uint32_t va = a.vbase + idx * a.stride;
    const uint32_t pa = va & 0x3FFFFFFF;
    if (pa >= a.plo && pa < a.plim && (va & 0xFFFFC000u) != 0xE0000000u)
        return nwii::runtime::g_mmu->base_ + pa;
    return nwii::runtime::g_mmu ? nwii::runtime::g_mmu->get_ptr(va) : nullptr;
}
inline uint32_t ReadIdx(VtxAttrMask m, const uint8_t*& s) {
    if (m == VtxAttrMask::Index8) return *s++;
    const uint32_t v = (s[0] << 8) | s[1];
    s += 2;
    return v;
}
// Vector attribute: all n components written (zeros when unreadable).
inline void ReadV(const VAttr& a, const uint8_t*& s, float* out) {
    if (a.mask == VtxAttrMask::Direct) {
        a.fn(s, out, a.inv);
        s += a.bytes;
        return;
    }
    const uint32_t idx = ReadIdx(a.mask, s);
    if (const uint8_t* p = ArrayPtr(a, idx)) { a.fn(p, out, a.inv); return; }
    for (int i = 0; i < a.n; i++) out[i] = 0.0f;
}
void InitVec(VAttr& a, VtxAttrMask mask, VtxAttrType type, uint8_t shift, int n,
             uint32_t base, uint32_t stride) {
    a.mask = mask;
    a.n = (uint8_t)n;
    a.bytes = (uint8_t)(TypeSize(type) * n);
    a.fn = PickRd(type, n);
    // Floats ignore the shift (as DecodeScalar); 1/2^s is exact.
    a.inv = 1.0f / (float)(1u << (shift & 31));
    SetupArray(a, base, stride);
}
} // namespace

void FifoParser::DecodeDraw(GXCommand& c) {
    static const bool s_old = NWII_GETENV("NWII_OLDDECODE") != nullptr;
    static const bool s_check = NWII_GETENV("NWII_DECODECHECK") != nullptr;
    if (s_old) { DecodeDrawRef(c); return; }
    if (c.type != GXCommandType::DrawPrimitive || !c.raw || !c.vertices.empty())
        return;
    std::shared_ptr<DrawRaw> keep_raw;
    GXCommand ref;  // NWII_DECODECHECK: reference decode before and after
    if (s_check) {
        keep_raw = c.raw;
        ref.type = GXCommandType::DrawPrimitive;
        ref.raw = keep_raw;
        DecodeDrawRef(ref);
    }
    const DrawRaw& r = *c.raw;
    const uint8_t* const buf = r.bytes.get();
    const size_t buf_size = buf ? r.nbytes : 0;
    {
        const size_t n = r.count ? r.count : 1;
        const int lo = vtx_class_floor(n);
        bool got = false;
        for (int k = lo; k < kVtxClasses && k <= lo + 2 && !got; ++k) {
            auto& cls = s_vtx_pool_cls[k];
            if (cls.empty() || cls.back().capacity() < n) continue;
            c.vertices = std::move(cls.back());
            cls.pop_back();
            --s_vtx_pool_count;
            s_vtx_pool_bytes -= c.vertices.capacity() * sizeof(VertexData);
            got = true;
        }
        if (!got) {
            size_t want = size_t(1) << (lo + (n & (n - 1) ? 1 : 0));
            c.vertices.reserve(want);
        }
    }
    c.vertices.reserve(r.count);

    // Per-draw plan.
    const VATSlot& vat = r.vat;
    const size_t vsize = VertexSize(vat);
    uint32_t n_ok = r.count;
    if (vsize && (size_t)r.count * vsize > buf_size) n_ok = (uint32_t)(buf_size / vsize);
    const bool truncated = n_ok < r.count;

    uint8_t texmat_slots[8];
    int n_texmat = 0;
    for (int t = 0; t < 8; t++)
        if (vat.texMatIdx[t]) texmat_slots[n_texmat++] = (uint8_t)t;

    VAttr pos, nrm, tex[8];
    const bool has_pos = vat.posMask != VtxAttrMask::None;
    const int pos_n = vat.posElements ? 3 : 2;
    if (has_pos)
        InitVec(pos, vat.posMask, vat.posType, vat.posShift, pos_n, r.arrayBase[0], r.arrayStride[0]);
    const bool nrm_idx3 = vat.nrmIndex3 && vat.nrmElements &&
                          (vat.nrmMask == VtxAttrMask::Index8 || vat.nrmMask == VtxAttrMask::Index16);
    const size_t nrm_idx_bytes = (vat.nrmMask == VtxAttrMask::Index16) ? 2 : 1;
    const bool read_nrm = vat.nrmMask != VtxAttrMask::None && r.need_normal;
    size_t nrm_skip = 0;
    if (read_nrm) {
        const int nt = (int)vat.nrmType;
        const int nrm_frac = (nt == 0 || nt == 1) ? 6 : (nt == 2 || nt == 3) ? 14 : 0;
        InitVec(nrm, vat.nrmMask, vat.nrmType, (uint8_t)nrm_frac, vat.nrmElements ? 9 : 3,
                r.arrayBase[1], r.arrayStride[1]);
    } else {
        nrm_skip = AttrBytes(vat.nrmMask, vat.nrmType, vat.nrmElements ? 9 : 3, false);
    }
    const size_t nrm_extra = nrm_idx3 ? 2 * nrm_idx_bytes : 0;
    const bool has_clr = vat.clrMask[0] != VtxAttrMask::None;
    VAttr clr;
    if (has_clr) {
        clr.mask = vat.clrMask[0];
        clr.bytes = (uint8_t)ColorBytes(vat.clrType[0]);
        SetupArray(clr, r.arrayBase[2], r.arrayStride[2]);
    }
    const VtxAttrType clr_type = vat.clrType[0];
    const size_t clr1_skip = AttrBytes(vat.clrMask[1], vat.clrType[1], 1, true);
    uint8_t tex_slots[8];
    int n_tex = 0;
    for (int t = 0; t < 8; t++) {
        if (vat.texMask[t] == VtxAttrMask::None) continue;
        tex_slots[n_tex++] = (uint8_t)t;
        InitVec(tex[t], vat.texMask[t], vat.texType[t], vat.texShift[t],
                vat.texElements[t] ? 2 : 1, r.arrayBase[4 + t], r.arrayStride[4 + t]);
    }
    const float* bank = r.snap_bank ? r.snap_bank.get() : nullptr;

    const uint8_t* s = buf;
    VertexData vtx;
    for (uint32_t i = 0; i < n_ok; i++) {
        vtx.has_norm = false;
        vtx.has_color = false;
        vtx.pre_xf = false;
        vtx.posMtxIdx = r.defPosMtxIdx;
        for (int t = 0; t < 8; t++) {
            vtx.texMtxIdx[t] = r.defTexMtxIdx[t];
            vtx.has_tex[t] = false;
        }
        if (vat.posMatIdx) vtx.posMtxIdx = *s++;
        if (g_skindbg && vtx.posMtxIdx < 64) {
            g_skin_used_rows |= (1ull << vtx.posMtxIdx);
            if (!(g_skin_loaded_rows & (1ull << vtx.posMtxIdx)))
                g_skin_used_missing |= (1ull << vtx.posMtxIdx);
        }
        for (int k = 0; k < n_texmat; k++) vtx.texMtxIdx[texmat_slots[k]] = *s++;
        vtx.has_pos = has_pos;
        vtx.pos[2] = 0.0f;
        if (has_pos) ReadV(pos, s, vtx.pos);
        else { vtx.pos[0] = vtx.pos[1] = 0.0f; }
        vtx.raw_pos[0] = vtx.pos[0]; vtx.raw_pos[1] = vtx.pos[1]; vtx.raw_pos[2] = vtx.pos[2];
        if (read_nrm) {
            vtx.has_norm = true;
            float nbt[9];
            ReadV(nrm, s, nbt);
            vtx.norm[0] = nbt[0]; vtx.norm[1] = nbt[1]; vtx.norm[2] = nbt[2];
            vtx.raw_norm[0] = nbt[0]; vtx.raw_norm[1] = nbt[1]; vtx.raw_norm[2] = nbt[2];
        } else {
            vtx.raw_norm[0] = vtx.raw_norm[1] = vtx.raw_norm[2] = 0.0f;
            s += nrm_skip;
        }
        s += nrm_extra;
        if (has_clr) {
            float* col = vtx.color;
            if (clr.mask == VtxAttrMask::Direct) {
                DecodeColor(s, clr_type, col);
                s += clr.bytes;
            } else {
                const uint32_t idx = ReadIdx(clr.mask, s);
                if (const uint8_t* p = ArrayPtr(clr, idx)) DecodeColor(p, clr_type, col);
                else col[0] = col[1] = col[2] = col[3] = 1.0f;
            }
            vtx.has_color = true;
        }
        s += clr1_skip;
        for (int k = 0; k < n_tex; k++) {
            const int t = tex_slots[k];
            vtx.has_tex[t] = true;
            vtx.tex[t][1] = 0.0f;
            ReadV(tex[t], s, vtx.tex[t]);
        }

        if (bank && has_pos) {
            const uint32_t pb = (uint32_t)vtx.posMtxIdx * 4;
            const uint32_t nb = 3u * (vtx.posMtxIdx & 31);
            if (pb + 12 <= 256 && nb + 9 <= 96) {
                const float* m = bank + pb;
                float x = vtx.pos[0], y = vtx.pos[1], z = vtx.pos[2];
                vtx.pos[0] = m[0]*x + m[1]*y + m[2]*z + m[3];
                vtx.pos[1] = m[4]*x + m[5]*y + m[6]*z + m[7];
                vtx.pos[2] = m[8]*x + m[9]*y + m[10]*z + m[11];
                if (vtx.has_norm) {
                    const float* n = bank + 256 + nb;
                    float a = vtx.norm[0], b = vtx.norm[1], cc = vtx.norm[2];
                    vtx.norm[0] = n[0]*a + n[1]*b + n[2]*cc;
                    vtx.norm[1] = n[3]*a + n[4]*b + n[5]*cc;
                    vtx.norm[2] = n[6]*a + n[7]*b + n[8]*cc;
                }
                vtx.pre_xf = true;
            }
        } else if (r.have_snap_mtx && has_pos) {
            const float* m = r.snap_pos_mtx;
            float x = vtx.pos[0], y = vtx.pos[1], z = vtx.pos[2];
            vtx.pos[0] = m[0]*x + m[1]*y + m[2]*z + m[3];
            vtx.pos[1] = m[4]*x + m[5]*y + m[6]*z + m[7];
            vtx.pos[2] = m[8]*x + m[9]*y + m[10]*z + m[11];
            if (vtx.has_norm) {
                const float* n = r.snap_nrm_mtx;
                float a = vtx.norm[0], b = vtx.norm[1], cc = vtx.norm[2];
                vtx.norm[0] = n[0]*a + n[1]*b + n[2]*cc;
                vtx.norm[1] = n[3]*a + n[4]*b + n[5]*cc;
                vtx.norm[2] = n[6]*a + n[7]*b + n[8]*cc;
            }
            vtx.pre_xf = true;
        }
        c.vertices.push_back(vtx);
    }
    if (s_check) {
        static uint64_t s_draws = 0, s_bad = 0;
        bool bad = ref.vertices.size() != c.vertices.size();
        auto eq = [](const float* a, const float* b, int n) { return std::memcmp(a, b, n * 4) == 0; };
        for (size_t i = 0; !bad && i < ref.vertices.size(); i++) {
            const VertexData &x = ref.vertices[i], &y = c.vertices[i];
            bad = x.has_pos != y.has_pos || x.has_norm != y.has_norm || x.has_color != y.has_color ||
                  x.pre_xf != y.pre_xf || x.posMtxIdx != y.posMtxIdx ||
                  std::memcmp(x.texMtxIdx, y.texMtxIdx, 8) || std::memcmp(x.has_tex, y.has_tex, 8) ||
                  !eq(x.raw_pos, y.raw_pos, 3);
            if (!bad && x.has_pos) bad = !eq(x.pos, y.pos, 3);
            if (!bad && x.has_norm) bad = !eq(x.norm, y.norm, 3) || !eq(x.raw_norm, y.raw_norm, 3);
            if (!bad && x.has_color) bad = !eq(x.color, y.color, 4);
            for (int t = 0; !bad && t < 8; t++)
                if (x.has_tex[t]) bad = !eq(x.tex[t], y.tex[t], 2);
        }
        ++s_draws;
        if (bad) {
            // Guest RAM may change between the two decodes (the game keeps
            // running): only a mismatch that a second reference decode agrees
            // with the first one counts.
            GXCommand ref2;
            ref2.type = GXCommandType::DrawPrimitive;
            ref2.raw = keep_raw;
            DecodeDrawRef(ref2);
            bool stable = ref2.vertices.size() == ref.vertices.size();
            for (size_t i = 0; stable && i < ref.vertices.size(); i++)
                stable = !std::memcmp(ref.vertices[i].pos, ref2.vertices[i].pos, 12) &&
                         !std::memcmp(ref.vertices[i].tex, ref2.vertices[i].tex, 64) &&
                         !std::memcmp(ref.vertices[i].color, ref2.vertices[i].color, 16);
            if (!stable) bad = false;
        }
        if (bad && s_bad++ < 10) {
            printf("[DECODECHECK] mismatch: %zu vs %zu vertices\n", ref.vertices.size(),
                   c.vertices.size());
            for (size_t i = 0; i < ref.vertices.size() && i < c.vertices.size() && i < 3; i++) {
                const VertexData &x = ref.vertices[i], &y = c.vertices[i];
                printf("  v%zu ref pos=%g,%g,%g raw=%g,%g,%g n=%d c=%d xf=%d m=%u | fast pos=%g,%g,%g raw=%g,%g,%g n=%d c=%d xf=%d m=%u\n",
                       i, x.pos[0], x.pos[1], x.pos[2], x.raw_pos[0], x.raw_pos[1], x.raw_pos[2], x.has_norm, x.has_color, x.pre_xf, x.posMtxIdx,
                       y.pos[0], y.pos[1], y.pos[2], y.raw_pos[0], y.raw_pos[1], y.raw_pos[2], y.has_norm, y.has_color, y.pre_xf, y.posMtxIdx);
                printf("     col ref %g,%g,%g,%g fast %g,%g,%g,%g tex0 ref %g,%g fast %g,%g\n", x.color[0], x.color[1], x.color[2], x.color[3],
                       y.color[0], y.color[1], y.color[2], y.color[3], x.tex[0][0], x.tex[0][1], y.tex[0][0], y.tex[0][1]);
            }
        }
        if ((s_draws & 0xFFFF) == 0)
            printf("[DECODECHECK] %llu draws, %llu mismatches\n", (unsigned long long)s_draws,
                   (unsigned long long)s_bad);
    }
    if (truncated) return;  // as before: the raw copy stays
    c.raw.reset();
}

size_t FifoParser::ParseShared(const std::shared_ptr<const std::vector<uint8_t>>& buf,
                               std::vector<GXCommand>& commands) {
    size_t offset = 0;
    OwnerScope own(buf);
    ParseStream(*buf, offset, commands, 0);
    return offset;
}

void FifoParser::Parse(std::vector<uint8_t>& fifo, std::vector<GXCommand>& commands) {
    static bool skin_init = (g_skindbg = NWII_GETENV("NWII_SKINDBG") != nullptr, true);
    (void)skin_init;
    if (g_skindbg) skin_report();
    size_t offset = 0;
    ParseStream(fifo, offset, commands, 0);

    
    if (offset > 0 && offset <= fifo.size())
        fifo.erase(fifo.begin(), fifo.begin() + offset);
}

static void ParseStream(const std::vector<uint8_t>& fifo, size_t& offset, std::vector<GXCommand>& commands, int depth) {
    const size_t fifo_size = fifo.size();
    while (offset < fifo_size) {
        uint8_t cmd = fifo[offset];

        if (cmd == 0x00) {
            
            offset++;
        } else if (cmd == 0x40) {
            
            if (offset + 9 > fifo_size) break;
            uint32_t dl_addr = Read32(fifo, offset + 1);
            uint32_t dl_size = Read32(fifo, offset + 5);
            // NWII_DLDBG: are we expanding the same lists over and over?
            static const bool dldbg = NWII_GETENV("NWII_DLDBG") != nullptr;
            if (dldbg) {
                static std::map<uint64_t, uint32_t> hits;
                static auto t0 = std::chrono::steady_clock::now();
                hits[((uint64_t)dl_addr << 32) | dl_size]++;
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now - t0).count() >= 2) {
                    t0 = now;
                    std::vector<std::pair<uint32_t, uint64_t>> top;
                    for (auto &kv : hits) top.push_back({kv.second, kv.first});
                    std::sort(top.rbegin(), top.rend());
                    printf("[DLDBG] distinct=%zu top:", hits.size());
                    for (size_t i = 0; i < top.size() && i < 5; i++)
                        printf(" %08X/%uB x%u", (uint32_t)(top[i].second >> 32),
                               (uint32_t)top[i].second, top[i].first);
                    printf("\n");
                    hits.clear();
                }
            }
            const size_t before_dl = commands.size();
            if (depth == 0 && nwii::runtime::g_parse_ring_base != ~0ull)
                s_dl_capture = nwii::runtime::GX_CaptureFetch(
                    nwii::runtime::g_parse_ring_base + offset, dl_addr, dl_size);
            ExpandDisplayList(dl_addr, dl_size, commands, depth);
            s_dl_capture.reset();
            static const bool s_dllog2 = NWII_GETENV("NWII_COPYLOG") != nullptr;
            if (s_dllog2) {
                static int n2 = 0;
                size_t draws = 0;
                for (size_t k = before_dl; k < commands.size(); ++k)
                    if (commands[k].type == GXCommandType::DrawPrimitive) ++draws;
                if (n2++ < 400)
                    printf("[CALLDL] -> %zu commands, %zu draws\n", commands.size() - before_dl, draws);
            }
            offset += 9;
        } else if (cmd == 0x78) {
            // Seam RMW marker (not a real GP opcode). Native GX handlers own
            // only some bits of GEN_MODE / CMODE0 / CP 0x30; merging at call
            // time raced this parser and used a base value up to a frame
            // stale, clobbering the other fields (texgen counts, dither bits,
            // texture matrix indices). The merge happens here instead, at the
            // marker's position in the stream, so the base is always current.
            if (offset + 11 > fifo_size) break;
            uint8_t kind = fifo[offset + 1];
            uint8_t reg  = fifo[offset + 2];
            uint32_t mask = Read32(fifo, offset + 3);
            uint32_t val  = Read32(fifo, offset + 7);
            GXCommand c;
            c.reg = reg;
            if (kind == 0) {
                uint32_t merged = (g_parse_bp[reg] & ~mask) | (val & mask);
                ParseBP(reg, merged);
                c.type = GXCommandType::BPRegister;
                c.val = merged;
            } else {
                uint32_t merged = (g_state.cp[reg] & ~mask) | (val & mask);
                g_state.cp[reg] = merged;
                ParseCP(reg, merged);
                c.type = GXCommandType::CPRegister;
                c.val = merged;
            }
            commands.push_back(std::move(c));
            offset += 11;
        } else if (cmd == 0x48) {
            
            offset++;
        } else if (cmd == 0x20 || cmd == 0x28 || cmd == 0x30 || cmd == 0x38) {
            if (depth > 0) g_prof_dl_loadindx++;
            if (offset + 5 > fifo_size) break;
            uint32_t val = Read32(fifo, offset + 1);
            int array = 12 + (cmd - 0x20) / 8;
            uint32_t index = val >> 16;
            uint32_t xf_addr = val & 0xFFF;
            int num = ((val >> 12) & 0xF) + 1;
            if (nwii::runtime::g_mmu) {
                GXCommand c;
                c.type = GXCommandType::XFRegister;
                c.reg = xf_addr;
                c.length = num - 1;
                // LOAD_INDX marker for the DL cache: array/num/index packed so
                // a cache hit can re-read live matrix data.
                c.val = 0x80000000u | ((uint32_t)(array - 12) << 24) |
                        ((uint32_t)num << 16) | (index & 0xFFFF);
                c.payload.resize(num);
                uint32_t base = g_state.arrayBase[array] +
                                index * g_state.arrayStride[array];
                std::shared_ptr<const std::vector<uint8_t>> cap;
                if (depth == 0 && nwii::runtime::g_parse_ring_base != ~0ull)
                    cap = nwii::runtime::GX_CaptureFetch(nwii::runtime::g_parse_ring_base + offset,
                                                         base, (uint32_t)num * 4);
                if (cap) {
                    // The matrix as it was when the game issued the load.
                    for (int i = 0; i < num; i++) {
                        const uint8_t *b = cap->data() + i * 4;
                        const uint32_t u = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 |
                                           (uint32_t)b[2] << 8 | b[3];
                        std::memcpy(&c.payload[i], &u, 4);
                    }
                } else {
                    for (int i = 0; i < num; i++)
                        c.payload[i] = nwii::runtime::g_mmu->read_f32(base + i * 4);
                }
                if (gx_trace()) {
                    static int ln = 0;
                    if (ln++ < 24) {
                        printf("[GXTRACE] LOAD_INDX arr=%d idx=%u xf=0x%03X n=%d base=0x%X stride=%u [",
                               array, index, xf_addr, num, base,
                               g_state.arrayStride[array]);
                        for (int i = 0; i < num && i < 8; i++)
                            printf("%.3f ", c.payload[i]);
                        printf("]\n");
                    }
                }
                if (g_skindbg && xf_addr < 0x100 && (xf_addr % 4) == 0)
                    g_skin_loaded_rows |= (1ull << (xf_addr / 4));
                if (xf_addr < 256 || (xf_addr >= 0x400 && xf_addr < 0x460))
                    ParseApplyMatrixWrite(xf_addr, c.payload);
                commands.push_back(std::move(c));
            }
            offset += 5;
        } else if (cmd == 0x61) {
            
            if (offset + 5 > fifo_size) break;
            uint8_t reg = fifo[offset + 1];
            uint32_t val = Read24(fifo, offset + 2);
            // BP 0xFE (BP_MASK) limits the next BP write to the bits it
            // sets; that write keeps the register's other bits and the mask
            // resets. GX uses it for partial updates; without it those
            // writes zeroed the rest of the register.
            static uint32_t s_bp_mask = 0xFFFFFF;
            if (reg == 0xFE) {
                s_bp_mask = val & 0xFFFFFF;
            } else {
                const uint32_t mask = s_bp_mask;
                if (s_bp_mask != 0xFFFFFF) {
                    val = (g_parse_bp[reg] & ~s_bp_mask & 0xFFFFFF) | (val & s_bp_mask);
                    s_bp_mask = 0xFFFFFF;
                }
                ParseBP(reg, val);

                GXCommand c;
                c.type = GXCommandType::BPRegister;
                c.reg = reg;
                c.val = val;
                c.bp_mask = mask;
                commands.push_back(std::move(c));
            }

            offset += 5;
        } else if (cmd == 0x08) {
            
            if (offset + 6 > fifo_size) break;
            uint8_t reg = fifo[offset + 1];
            uint32_t val = Read32(fifo, offset + 2);
            ParseCP(reg, val);

            GXCommand c;
            c.type = GXCommandType::CPRegister;
            c.reg = reg;
            c.val = val;
            commands.push_back(std::move(c));

            offset += 6;
        } else if (cmd == 0x10) {
            
            if (offset + 5 > fifo_size) break;
            uint16_t length = (fifo[offset + 1] << 8) | fifo[offset + 2];
            uint32_t total_size = 5 + ((length + 1) * 4);
            if (offset + total_size > fifo_size) break;

            GXCommand c;
            c.type = GXCommandType::XFRegister;
            c.length = length;
            c.reg = (fifo[offset + 3] << 8) | fifo[offset + 4];

            if (gx_trace() && c.reg >= 0x1020 && c.reg <= 0x1027) {
                static int xf_print_proj = 0;
                if (xf_print_proj++ < 5)
                    printf("[GXTRACE] XF proj load: len=%d reg=0x%04X\n", length, c.reg);
            }
            if (gx_trace() && c.reg < 0x100) {
                static int xf_print_mtx = 0;
                if (xf_print_mtx++ < 24)
                    printf("[GXTRACE] XF direct mtx: reg=0x%03X len=%d\n", c.reg, length + 1);
            }

            // NWII_XFDBG: is the game actually animating the colour-channel
            // material/ambient registers? (0x100a-0x1011). Runs in the parser
            // so it works headless, where the renderer never runs.
            static const bool xfdbg = NWII_GETENV("NWII_XFDBG") != nullptr;
            if (xfdbg && c.reg >= 0x1009 && c.reg <= 0x1011) {
                static uint32_t last[9] = {0};
                static uint32_t changes[9] = {0};
                static uint64_t writes[9] = {0};
                static auto t0 = std::chrono::steady_clock::now();
                for (int i = 0; i <= length; i++) {
                    int r = c.reg + i - 0x1009;
                    if (r < 0 || r > 8) continue;
                    uint32_t v = Read32(fifo, offset + 5 + i * 4);
                    writes[r]++;
                    if (v != last[r]) { changes[r]++; last[r] = v; }
                }
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now - t0).count() >= 1) {
                    t0 = now;
                    printf("[XFDBG] chan/mat regs (reg: writes/changes last):");
                    static const char* nm[9] = {"numchan","amb0","amb1","mat0","mat1",
                                                "cc0","cc1","ac0","ac1"};
                    for (int r = 0; r < 9; r++)
                        printf(" %s:%llu/%u=%08X", nm[r],
                               (unsigned long long)writes[r], changes[r], last[r]);
                    printf("\n");
                }
            }

            int num_floats = length + 1;
            c.payload.resize(num_floats);
            for (int i = 0; i < num_floats; ++i) {
                uint32_t val = Read32(fifo, offset + 5 + (i * 4));
                std::memcpy(&c.payload[i], &val, 4);
            }

            ParseApplyMatrixWrite(c.reg, c.payload);

            static const bool s_tglog = NWII_GETENV("NWII_TEXGENLOG") != nullptr;
            if (s_tglog && c.reg >= 0x1000 && c.reg < 0x1100) {
                static uint32_t hist[256] = {};
                static uint64_t total = 0;
                for (int i = 0; i < num_floats && c.reg + i < 0x1100; ++i)
                    hist[c.reg + i - 0x1000]++;
                if ((++total & 0xFFF) == 0) {
                    printf("[XFW] regs written:");
                    for (int r = 0; r < 256; ++r)
                        if (hist[r]) printf(" %03X:%u", 0x1000 + r, hist[r]);
                    printf("\n");
                    fflush(stdout);
                }
            }

            commands.push_back(std::move(c));

            offset += total_size;
        } else if (cmd >= 0x80 && cmd <= 0xBF) {
            
            if (offset + 3 > fifo_size) break;

            uint16_t vtx_count = (fifo[offset + 1] << 8) | fifo[offset + 2];
            uint8_t vat_idx = cmd & 0x07;

            VATSlot& vat = g_state.vat[vat_idx];

            // Vertex size is constant for a draw (every attribute is either
            // direct with a fixed byte width or a fixed 1/2-byte index), so
            // the payload length is known without touching the vertices.
            // Decode is deferred: frame-skip drops most draws, and decoding
            // only survivors is what keeps parse cost off the drain path.
            size_t vsize = VertexSize(vat);
            size_t need = 3 + (size_t)vtx_count * vsize;
            if (offset + need > fifo_size) break; // incomplete: wait for more

            const auto sn0 = g_gxprof_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            GXCommand c;
            c.type = GXCommandType::DrawPrimitive;
            c.prim_type = cmd & 0xF8;
            c.raw = NewDrawRaw();
            c.raw->vat = vat;
            c.raw->defPosMtxIdx = g_state.defPosMtxIdx;
            std::memcpy(c.raw->defTexMtxIdx, g_state.defTexMtxIdx, 8);
            // Snapshot this draw's position/normal matrix from the parse-time
            // shadow, unless the draw carries a per-vertex matrix index (then
            // each vertex may use a different matrix — fall back to live).
            if (vat.posMatIdx) {
                // Per-vertex matrix index: freeze the entire bank, because the
                // vertices in this one draw will index different slots and the
                // renderer's live copy is whatever the frame ended up with.
                bool any = false;
                for (int k = 0; k < 256 && !any; ++k) any = g_parse_posmtx[k] != 0.0f;
                if (any) {
                    if (s_bank_dirty || !s_bank_snap) {
                        std::shared_ptr<float> b(new float[256 + 96], std::default_delete<float[]>());
                        std::memcpy(b.get(), g_parse_posmtx, 256 * sizeof(float));
                        std::memcpy(b.get() + 256, g_parse_nrmmtx, 96 * sizeof(float));
                        s_bank_snap = std::move(b);
                        s_bank_dirty = false;
                    }
                    c.raw->snap_bank = s_bank_snap;
                }
            } else {
                uint32_t pb = (uint32_t)g_state.defPosMtxIdx * 4;
                uint32_t nb = 3u * (g_state.defPosMtxIdx & 31);
                if (pb + 12 <= 256 && nb + 9 <= 96) {
                    const float* pm = &g_parse_posmtx[pb];
                    // Only trust the snapshot if the slot was actually written
                    // (a zero matrix = never loaded in the parse shadow) — else
                    // fall back to the renderer's live matrix.
                    bool nonzero = false;
                    for (int k = 0; k < 12 && !nonzero; ++k) nonzero = pm[k] != 0.0f;
                    if (nonzero) {
                        std::memcpy(c.raw->snap_pos_mtx, pm, 12 * sizeof(float));
                        std::memcpy(c.raw->snap_nrm_mtx, &g_parse_nrmmtx[nb], 9 * sizeof(float));
                        c.raw->have_snap_mtx = true;
                    }
                }
            }
            if (g_skindbg) {
                g_skin_draws_total++;
                if (vat.posMatIdx) g_skin_draws_pmidx++;
                if (g_state.defPosMtxIdx != 0) g_skin_defnz++;
                if (c.raw->have_snap_mtx) g_skin_snapped++;
            }
            // Normals only matter when a colour channel is lit (XF 0x100e/0x100f
            // bit1); decoding them otherwise is pure cost.
            // ... or when a texgen reads the normal (environment maps).
            c.raw->need_normal = ParseNeedNormal(g_parse_bp[0] & 0xF);
            std::memcpy(c.raw->arrayBase, g_state.arrayBase, sizeof(c.raw->arrayBase));
            std::memcpy(c.raw->arrayStride, g_state.arrayStride, sizeof(c.raw->arrayStride));
            c.raw->count = vtx_count;
            if (s_cur_owner && s_cur_owner->get() == &fifo) {
                c.raw->bytes = std::shared_ptr<const uint8_t>(*s_cur_owner, fifo.data() + offset + 3);
            } else {
                auto v = std::make_shared<const std::vector<uint8_t>>(
                    fifo.begin() + offset + 3, fifo.begin() + offset + need);
                c.raw->bytes = std::shared_ptr<const uint8_t>(v, v->data());
            }
            c.raw->nbytes = (uint32_t)(need - 3);
            static const bool vatdbg = NWII_GETENV("NWII_VATDBG") != nullptr;
            if (vatdbg) {
                // Compact VAT signature: does the computed vsize land the next
                // byte on a plausible opcode? If not, vsize is wrong.
                uint8_t nb = (offset + need < fifo_size) ? fifo[offset + need] : 0;
                bool good = (nb==0||nb==0x08||nb==0x10||nb==0x61||nb==0x40||nb==0x48||
                             (nb>=0x20&&nb<=0x38)||(nb>=0x80&&nb<=0xBF));
                uint32_t sig = (vat.posMatIdx?1:0) | ((uint32_t)vat.posType<<1) |
                    ((uint32_t)vat.posElements<<4) | ((uint32_t)vat.nrmMask<<5) |
                    ((uint32_t)vat.nrmType<<7) | ((uint32_t)vat.nrmElements<<10) |
                    ((uint32_t)vat.clrMask[0]<<11) | ((uint32_t)vat.clrType[0]<<13) |
                    ((uint32_t)vat.texMask[0]<<16) | ((uint32_t)vat.texType[0]<<18);
                static std::map<uint32_t,std::pair<uint64_t,uint64_t>> sigs; // sig->(count,badnext)
                auto& e = sigs[sig]; e.first++;
                if(!good){ e.second++;
                    // scan forward for the next plausible opcode to learn the
                    // TRUE payload size, vs our computed 'need'.
                    size_t scan=offset+3;
                    while(scan<fifo_size && scan<offset+3+(size_t)vtx_count*64){
                        uint8_t b=fifo[scan];
                        if(b==0||b==0x08||b==0x10||b==0x61||b==0x40||b==0x48||
                           (b>=0x20&&b<=0x38)||(b>=0x80&&b<=0xBF)) break;
                        scan++;
                    }
                    size_t actual_payload=scan-(offset+3);
                    static int shown=0;
                    if(shown++<30 && vtx_count>0)
                        printf("[SZERR] vtx_count=%u our_vsize=%zu our_need=%zu actual_payload=%zu actual_per_vtx=%.2f nextbyte=0x%02X\n",
                            vtx_count, VertexSize(vat), need-3, actual_payload,
                            (double)actual_payload/vtx_count, scan<fifo_size?fifo[scan]:0);
                }
                static auto t0=std::chrono::steady_clock::now();
                auto now=std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now-t0).count()>=2){
                    t0=now;
                    printf("[VAT] sig(posMI,posT,posE,nrmM,nrmT,nrmE,clrM,clrT,texM,texT)=count/badnext vsize:\n");
                    for(auto&kv:sigs){uint32_t g=kv.first;
                        printf("  (%d,%d,%d,%d,%d,%d,%d,%d,%d,%d)=%llu/%llu sz=%zu\n",
                        g&1,(g>>1)&7,(g>>4)&1,(g>>5)&3,(g>>7)&7,(g>>10)&1,(g>>11)&3,(g>>13)&7,(g>>16)&3,(g>>18)&7,
                        (unsigned long long)kv.second.first,(unsigned long long)kv.second.second,VertexSize(vat));}
                    sigs.clear();
                }
            }
            g_prof_draws++;
            g_prof_draw_bytes += need;

            commands.push_back(std::move(c));
            offset += need;
            if (g_gxprof_on)
                g_prof_snap_us += std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - sn0).count();
        } else {
            g_prof_unknown++;
            // NWII_DESYNC: histogram the byte the parser can't recognise, plus
            // the 3 bytes before it (where the previous command over/under-ran).
            static const bool desync = NWII_GETENV("NWII_DESYNC") != nullptr;
            if (desync) {
                static uint64_t hist[256] = {0};
                static auto t0 = std::chrono::steady_clock::now();
                hist[fifo[offset]]++;
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::seconds>(now - t0).count() >= 2) {
                    t0 = now;
                    printf("[DESYNC] top unknown opcodes:");
                    for (int pass = 0; pass < 6; pass++) {
                        int bi = 0; uint64_t bv = 0;
                        for (int i = 0; i < 256; i++) if (hist[i] > bv) { bv = hist[i]; bi = i; }
                        if (!bv) break;
                        printf(" 0x%02X:%llu", bi, (unsigned long long)bv);
                        hist[bi] = 0;
                    }
                    printf("\n");
                    for (int i = 0; i < 256; i++) hist[i] = 0;
                }
            }
            offset++;
        }
    }
}

} 

// Sizes of the parser's caches, for the [GXMEM] log line.
namespace nwii::runtime::gx {
void GXParserMemStats(std::ostream& os) {
    size_t cmds = 0, draws = 0, raw_bytes = 0;
    for (const auto& [k, e] : s_dl_cache) {
        cmds += e.cmds.size();
        for (const auto& c : e.cmds)
            if (c.type == GXCommandType::DrawPrimitive && c.raw && c.raw->bytes) {
                ++draws;
                raw_bytes += c.raw->nbytes;
            }
    }
    os << " dlcache=" << s_dl_cache.size() << "/" << cmds << "cmds/" << draws
       << "draws/" << (raw_bytes >> 20) << "MB vtxpool=" << s_vtx_pool_count
       << "/" << (s_vtx_pool_bytes >> 20) << "MB";
}
}
