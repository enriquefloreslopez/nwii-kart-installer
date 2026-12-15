#pragma once
#include <array>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <csetjmp>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>
#include <memory>
#include <mutex>
#include <atomic>
#include <queue>
#include <stack>

#if defined(_MSC_VER) && !defined(__clang__)
// The recompiler emits GCC/Clang byte-swap builtins (lwbrx/stwbrx).
#include <stdlib.h>
#define __builtin_bswap16 _byteswap_ushort
#define __builtin_bswap32 _byteswap_ulong
#define __builtin_bswap64 _byteswap_uint64
#endif

namespace nwii {
namespace runtime {

struct ConditionField {
  bool lt; 
  bool gt; 
  bool eq; 
  bool so; 

  ConditionField() : lt(false), gt(false), eq(false), so(false) {}
};

void GX_WGPIPE_Write8(uint8_t val);
void GX_WGPIPE_Write16(uint16_t val);
void GX_WGPIPE_Write32(uint32_t val);
void GX_DL_Snapshot(uint32_t addr, uint32_t size);
std::shared_ptr<const std::vector<uint8_t>> GX_DL_Fetch(uint32_t addr, uint32_t size);
void GX_WGPIPE_WriteF32(float val);
void GX_WGPIPE_WriteF64(double val);

uint16_t HW_Reg_Read16(uint32_t addr);
uint32_t HW_Reg_Read32(uint32_t addr);
void HW_Reg_Write16(uint32_t addr, uint16_t val);
void HW_Reg_Write32(uint32_t addr, uint32_t val);

struct CPUContext;
void init_ipc_client(CPUContext &ctx);
bool handle_syscall(CPUContext &ctx);
bool process_pending_callbacks(CPUContext &ctx);
// Backward branches the generated code may skip before calling
// process_pending_callbacks again. Set by that function when nothing is
// pending, so loops do not pay a call (and the register spills around it)
// on every iteration.
extern uint32_t g_ppc_skip;

struct CallbackInfo {
    uint32_t cb_addr;
    uint32_t arg1;
    uint32_t arg2;
    bool is_irq;
};



void watch_hit(uint32_t addr, uint32_t value, int width);
// Out-of-line, cold paths of guest memory accesses (hardware registers, the
// write-gather pipe, watchpoints). Defined in the class they were implicitly
// inline and -O3 copied them into each of the ~500,000 accesses of the
// generated code: 20 ARM instructions per PowerPC instruction, so the hot
// code did not fit the instruction cache.
//
// On AArch64 they also keep the caller's registers (preserve_most): with the
// normal convention every call site moved its live values to callee-saved
// registers and back and rebuilt its constants around the call (~15
// instructions per site, thousands of sites per function), which spread the
// hot code further over the Cortex-A73's 64 KB instruction cache.
#if defined(_MSC_VER) && !defined(__clang__)
#define NW_SLOWPATH __declspec(noinline)
#elif defined(__aarch64__) && defined(__clang__)
#define NW_SLOWPATH __attribute__((noinline, cold, preserve_most))
#else
#define NW_SLOWPATH __attribute__((noinline, cold))
#endif
extern uint32_t g_watch_addr;
// Watchpoints (NWII_WATCH) are a PC debugging aid; the Android build drops
// the check from every guest store.
#if defined(__ANDROID__)
constexpr bool kNoWatch = true;
#else
constexpr bool kNoWatch = false;
#endif

// The guest physical address space (1 GB, physical = address & 0x3FFFFFFF)
// as one host mapping: MEM1 at 0, MEM2 at 0x10000000, the locked cache at
// 0x20000000. Untouched pages cost nothing (reserved lazily by the OS).
uint8_t *mmu_alloc_address_space(size_t bytes);

// A window of that space with the vector-like calls older code uses.
struct MemRegion {
  uint8_t *p = nullptr;
  size_t n = 0;
  uint8_t *data() const { return p; }
  size_t size() const { return n; }
  uint8_t &operator[](size_t i) const { return p[i]; }
};

// Strict Dolphin-accurate MMU
struct MMU {
  static constexpr uint32_t kSpace = 0x40000000u;
  static constexpr uint32_t kMem2Base = 0x10000000u, kLockedBase = 0x20000000u;
  uint8_t *base_ = nullptr;
  MemRegion mem1;
  MemRegion mem2;

  // Broadway locked cache: 16 KB of scratch memory at 0xE0000000 that the
  // SDK fills and drains with DMA (LCLoadBlocks/LCStoreBlocks). nw4r g3d
  // computes model matrices there and the THP decoder uses it for JPEG.
  MemRegion locked_cache;

  MMU() {
    // Plus a guard so an 8-byte access at the very end stays inside.
    base_ = mmu_alloc_address_space(kSpace + 0x10000);
    mem1 = {base_, 24 * 1024 * 1024 + 8};
    mem2 = {base_ + kMem2Base, 64 * 1024 * 1024 + 8};
    locked_cache = {base_ + kLockedBase, 16 * 1024 + 8};
    m1_ = mem1.data();
    m2_ = mem2.data();
  }

  // Fast path: every physical address outside the hardware registers
  // (0x0C000000-0x0DFFFFFF: MMIO and the write-gather pipe) is plain host
  // memory at base_ + physical address -- RAM, the locked cache, or zero
  // pages where nothing is mapped on the console. One mask, one test, one
  // access; this sits in some 500,000 places in the generated code, which
  // used to pay two range tests, two pointer loads and a null check each.
  // Address 0xC keeps its old special case (reads 0, writes ignored).
  static constexpr uint32_t kMem1Size = 24u << 20, kMem2Size = 64u << 20;
  uint8_t *m1_ = nullptr, *m2_ = nullptr;
  inline uint8_t *ram_ptr(uint32_t paddr, uint32_t n) const {
    (void)n;
    if ((paddr & 0x3E000000u) == 0x0C000000u || paddr == 0xC) return nullptr;
    return base_ + paddr;
  }
  inline uint8_t read8(uint32_t addr) {
    if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 1)) return *r;
    return read8_slow(addr);
  }
  inline uint16_t read16(uint32_t addr) {
    if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 2)) {
      uint16_t v; std::memcpy(&v, r, 2); return __builtin_bswap16(v);
    }
    return read16_slow(addr);
  }
  inline uint32_t read32(uint32_t addr) {
    if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 4)) {
      uint32_t v; std::memcpy(&v, r, 4); return __builtin_bswap32(v);
    }
    return read32_slow(addr);
  }
  inline uint64_t read64(uint32_t addr) {
    if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 8)) {
      uint64_t v; std::memcpy(&v, r, 8); return __builtin_bswap64(v);
    }
    return read64_slow(addr);
  }
  inline double read_f64(uint32_t addr) {
    const uint64_t v = read64(addr);
    double d; std::memcpy(&d, &v, 8); return d;
  }
  inline void write8(uint32_t addr, uint8_t value) {
    if (kNoWatch || !g_watch_addr)
      if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 1)) { *r = value; return; }
    write8_slow(addr, value);
  }
  inline void write16(uint32_t addr, uint16_t value) {
    if (kNoWatch || !g_watch_addr)
      if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 2)) {
        const uint16_t v = __builtin_bswap16(value); std::memcpy(r, &v, 2); return;
      }
    write16_slow(addr, value);
  }
  inline void write32(uint32_t addr, uint32_t value) {
    if (kNoWatch || !g_watch_addr)
      if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 4)) {
        const uint32_t v = __builtin_bswap32(value); std::memcpy(r, &v, 4); return;
      }
    write32_slow(addr, value);
  }
  inline void write64(uint32_t addr, uint64_t value) {
    if (kNoWatch || !g_watch_addr)
      if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 8)) {
        const uint64_t v = __builtin_bswap64(value); std::memcpy(r, &v, 8); return;
      }
    write64_slow(addr, value);
  }
  inline void write_f32(uint32_t addr, float value) {
    uint32_t v; std::memcpy(&v, &value, 4);
    if (kNoWatch || !g_watch_addr)
      if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 4)) {
        v = __builtin_bswap32(v); std::memcpy(r, &v, 4); return;
      }
    write_f32_slow(addr, value);
  }
  inline void write_f64(uint32_t addr, double value) {
    uint64_t v; std::memcpy(&v, &value, 8);
    if (kNoWatch || !g_watch_addr)
      if (uint8_t *r = ram_ptr(addr & 0x3FFFFFFF, 8)) {
        v = __builtin_bswap64(v); std::memcpy(r, &v, 8); return;
      }
    write_f64_slow(addr, value);
  }

  inline uint8_t *get_ptr(uint32_t addr) {
    if ((addr & 0xFFFFC000u) == 0xE0000000u)
      return &locked_cache[addr & 0x3FFF];
    uint32_t paddr = addr & 0x3FFFFFFF; 
    if (paddr < mem1.size() - 8) {
        return &mem1[paddr];
    } else if (paddr >= 0x10000000 && paddr < 0x10000000 + mem2.size() - 8) {
        return &mem2[paddr - 0x10000000];
    }
    return nullptr;
  }

  inline bool is_hw_reg(uint32_t paddr) const {
      return (paddr >= 0x0C000000 && paddr < 0x0C010000) || 
             (paddr >= 0x0D000000 && paddr < 0x0D010000);
  }

  NW_SLOWPATH uint8_t read8_slow(uint32_t addr) {
    uint32_t paddr = addr & 0x3FFFFFFF;

    if (is_hw_reg(paddr)) {
        
        uint32_t val = HW_Reg_Read32(paddr & ~3);
        int shift = 24 - ((paddr & 3) * 8);
        return (val >> shift) & 0xFF;
    }
    uint8_t *ptr = get_ptr(addr);
    return ptr ? *ptr : 0;
  }

  void custom_watch(uint32_t, uint32_t, int) {}

  NW_SLOWPATH void write8_slow(uint32_t addr, uint8_t value) {
    custom_watch(addr, value, 8);
    uint32_t paddr = addr & 0x3FFFFFFF;
    if (g_watch_addr && (paddr & ~3u) == (g_watch_addr & 0x3FFFFFFC))
      watch_hit(addr, value, 8);

    // The whole 0x0C008xxx page mirrors the write-gather pipe (Dolphin

    
    if ((paddr & 0xFFFFF000u) == 0x0C008000) { GX_WGPIPE_Write8(value); return; } 
    if (is_hw_reg(paddr)) return; 

    uint8_t *ptr = get_ptr(addr);
    if (ptr) *ptr = value;
  }

  NW_SLOWPATH uint16_t read16_slow(uint32_t addr) {
    uint32_t paddr = addr & 0x3FFFFFFF;

    if (is_hw_reg(paddr)) return HW_Reg_Read16(paddr);
    
    uint8_t *ptr = get_ptr(addr);
    if (ptr) return (ptr[0] << 8) | ptr[1];
    return 0;
  }

  NW_SLOWPATH void write16_slow(uint32_t addr, uint16_t value) {
    custom_watch(addr, value, 16);
    uint32_t paddr = addr & 0x3FFFFFFF;
    if (g_watch_addr && (paddr & ~3u) == (g_watch_addr & 0x3FFFFFFC))
      watch_hit(addr, value, 16);

    if ((paddr & 0xFFFFF000u) == 0x0C008000) { GX_WGPIPE_Write16(value); return; } 
    if (is_hw_reg(paddr)) { HW_Reg_Write16(paddr, value); return; }

    uint8_t *ptr = get_ptr(addr);
    if (ptr) { ptr[0] = value >> 8; ptr[1] = value & 0xFF; }
  }

  NW_SLOWPATH uint32_t read32_slow(uint32_t addr) {
    uint32_t paddr = addr & 0x3FFFFFFF;
    if (paddr == 0x0000000C) return 0; 

    if (is_hw_reg(paddr)) return HW_Reg_Read32(paddr);

    uint8_t *ptr = get_ptr(addr);
    if (!ptr) return 0;
    uint32_t val = ((uint32_t)ptr[0] << 24) | ((uint32_t)ptr[1] << 16) | ((uint32_t)ptr[2] << 8) | ptr[3];

    return val;
  }

  NW_SLOWPATH void write32_slow(uint32_t addr, uint32_t value) {
    custom_watch(addr, value, 32);
    uint32_t paddr = addr & 0x3FFFFFFF;
    if (paddr == 0x0000000C) return; 
    if (g_watch_addr && (paddr & ~3u) == (g_watch_addr & 0x3FFFFFFC))
      watch_hit(addr, value, 32);

    if ((paddr & 0xFFFFF000u) == 0x0C008000) { GX_WGPIPE_Write32(value); return; }
    if (is_hw_reg(paddr)) { HW_Reg_Write32(paddr, value); return; }

    uint8_t *ptr = get_ptr(addr);
    if (ptr) { ptr[0] = value >> 24; ptr[1] = (value >> 16) & 0xFF; ptr[2] = (value >> 8) & 0xFF; ptr[3] = value & 0xFF; }
  }

  float read_f32(uint32_t addr) { uint32_t val = read32(addr); float f; std::memcpy(&f, &val, 4); return f; }
  NW_SLOWPATH void write_f32_slow(uint32_t addr, float value) {
    uint32_t paddr = addr & 0x3FFFFFFF;
    
    uint32_t v;
    std::memcpy(&v, &value, sizeof(float));
    if (g_watch_addr && (paddr & ~3u) == (g_watch_addr & 0x3FFFFFFC))
      watch_hit(addr, v, 32);

    if ((paddr & 0xFFFFF000u) == 0x0C008000) { GX_WGPIPE_WriteF32(value); return; } 

    uint8_t *ptr = get_ptr(addr);
    if (ptr) {
      ptr[0] = v >> 24; ptr[1] = (v >> 16) & 0xFF; ptr[2] = (v >> 8) & 0xFF; ptr[3] = v & 0xFF;
    }
  }

  NW_SLOWPATH void write_f64_slow(uint32_t addr, double value) {
    uint32_t paddr = addr & 0x3FFFFFFF;
    
    uint64_t v;
    std::memcpy(&v, &value, sizeof(double));
    if (g_watch_addr && (paddr & ~7u) == (g_watch_addr & 0x3FFFFFF8))
      watch_hit(addr, v >> 32, 64);

    if ((paddr & 0xFFFFF000u) == 0x0C008000) { GX_WGPIPE_WriteF64(value); return; } 

    uint8_t *ptr = get_ptr(addr);
    if (ptr) {
      ptr[0] = v >> 56; ptr[1] = (v >> 48) & 0xFF; ptr[2] = (v >> 40) & 0xFF; ptr[3] = (v >> 32) & 0xFF;
      ptr[4] = (v >> 24) & 0xFF; ptr[5] = (v >> 16) & 0xFF; ptr[6] = (v >> 8) & 0xFF; ptr[7] = v & 0xFF;
    }
  }

  NW_SLOWPATH uint64_t read64_slow(uint32_t addr) {
    uint8_t *ptr = get_ptr(addr);
    if (!ptr) return 0;
    return ((uint64_t)ptr[0] << 56) | ((uint64_t)ptr[1] << 48) | ((uint64_t)ptr[2] << 40) | ((uint64_t)ptr[3] << 32) |
           ((uint64_t)ptr[4] << 24) | ((uint64_t)ptr[5] << 16) | ((uint64_t)ptr[6] << 8) | ptr[7];
  }
  NW_SLOWPATH void write64_slow(uint32_t addr, uint64_t value) {
    uint32_t paddr = addr & 0x3FFFFFFF;
    if (g_watch_addr && (paddr & ~7u) == (g_watch_addr & 0x3FFFFFF8))
      watch_hit(addr, value >> 32, 64);

    uint8_t *ptr = get_ptr(addr);
    if (!ptr) return;
    ptr[0] = value >> 56; ptr[1] = (value >> 48) & 0xFF; ptr[2] = (value >> 40) & 0xFF; ptr[3] = (value >> 32) & 0xFF;
    ptr[4] = (value >> 24) & 0xFF; ptr[5] = (value >> 16) & 0xFF; ptr[6] = (value >> 8) & 0xFF; ptr[7] = value & 0xFF;
  }
  NW_SLOWPATH double read_f64_slow(uint32_t addr) { 
      uint8_t *ptr = get_ptr(addr);
      if (ptr) {
          uint64_t val = ((uint64_t)ptr[0] << 56) | ((uint64_t)ptr[1] << 48) | ((uint64_t)ptr[2] << 40) | ((uint64_t)ptr[3] << 32) |
                         ((uint64_t)ptr[4] << 24) | ((uint64_t)ptr[5] << 16) | ((uint64_t)ptr[6] << 8) | ptr[7];
          double f; std::memcpy(&f, &val, 8); return f;
      }
      return 0.0;
  }

};

struct CPUContext {
  
  std::array<uint32_t, 32> gpr;

  std::array<double, 32> fpr;

  std::array<double, 32> ps1;

  std::array<ConditionField, 8> cr;

  uint32_t pc;    
  uint32_t lr;    
  uint32_t ctr;   
  uint32_t xer;   
  uint32_t msr;   
  uint32_t fpscr; 
  uint32_t srr0;  
  uint32_t srr1;  

  std::array<uint32_t, 8> gqr;
  std::array<uint32_t, 4> sprg; 

  struct BackupState {
    std::array<uint32_t, 32> gpr;
    std::array<double, 32> fpr;
    std::array<double, 32> ps1;
    std::array<ConditionField, 8> cr;
    uint32_t lr;
    uint32_t ctr;
    uint32_t xer;
    uint32_t pc;
    uint32_t srr0;
    uint32_t srr1;
    uint32_t msr;
    uint32_t fpscr;
    std::array<uint32_t, 8> gqr;
    std::array<uint32_t, 4> sprg;
  };
  std::stack<BackupState> backup_stack;
  bool in_callback = false;
  int callback_depth = 0;

  MMU mmu;

  uint32_t exception_pc;
  uint64_t inst_count = 0;
  
  std::atomic<bool> is_running;
  std::atomic<bool> vblank_pending;
  std::mutex cb_mutex;
  std::queue<CallbackInfo> pending_callbacks;
  
  std::atomic<int> pending_cb_count{0};
  jmp_buf exception_jmp_buf;

  uint32_t reservation_addr = 0xFFFFFFFF;

  

  uint32_t dispatch_saved_ctx = 0;

  // Locked-cache DMA registers (SPR 922/923) and HID2 (SPR 920).
  uint32_t hid2 = 0, dma_u = 0, dma_l = 0;

  // Writing DMA_L with the trigger bit moves 32-byte blocks between RAM and
  // the locked cache at once; the transfer never stays pending.
  void write_dma_l(uint32_t value) {
    constexpr uint32_t trigger = 0x2, load = 0x10;
    dma_l = value & ~trigger;
    if (!(value & trigger)) return;
    uint32_t blocks = ((dma_u & 0x1F) << 2) | ((value >> 2) & 3);
    if (blocks == 0) blocks = 128;
    const uint32_t ram = dma_u & 0xFFFFFFE0u;
    const uint32_t cache = 0xE0000000u | (value & 0x3FE0u);
    for (uint32_t i = 0; i < blocks * 32; i += 4) {
      const uint32_t c = 0xE0000000u | ((cache + i) & 0x3FFF);
      if (value & load)
        mmu.write32(c, mmu.read32(ram + i));
      else
        mmu.write32(ram + i, mmu.read32(c));
    }
  }

  // dcbz / dcbz_l: zero the 32-byte block holding the address.
  void zero_block(uint32_t addr) {
    addr &= ~31u;
    if (uint8_t *p = mmu.get_ptr(addr)) {
      std::memset(p, 0, 32);
      return;
    }
    for (uint32_t i = 0; i < 32; i += 4) mmu.write32(addr + i, 0);
  }

  
  bool ext_resched_pending = false;

  



  

  
  uint64_t tb_freq = 40500000;
  std::chrono::steady_clock::time_point tb_start =
      std::chrono::steady_clock::now();

  

  
  // Instruction count is a virtual clock: the guest gets a fixed number of
  // instructions per emulated frame and never falls behind. Real elapsed time
  // (NWII_WALLTB=1) is the hardware-accurate source, but while we run slower
  // than real time it starves the game — measured on MP7: same input script,
  // 122 DVD reads with the virtual clock vs 52 with the wall clock. Switch the
  // default once the drain is fast enough to keep up.
  // The Wii timebase runs at a fixed rate in real time (bus clock / 4). It
  // used to count executed instructions, which made game time pass 10-20x
  // slower than wall time (audio DMA at a tenth of its rate, slow timers).
  // NWII_INSTTB=1 brings back the instruction clock for debugging.
#if defined(__aarch64__)
  // ARM64: the generic timer counter, readable from user space in a couple of
  // cycles. clock_gettime was called twice per backward branch (about 4
  // million times a second) and cost a third of the game thread on the
  // Kirin 710. tb_start_ticks is set with tb_start; tb_mult is timebase ticks
  // per host tick in 32.32 fixed point.
  static uint64_t host_ticks() {
    uint64_t v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
  }
  uint64_t tb_start_ticks = host_ticks();
  mutable uint64_t tb_mult = 0;
  mutable uint64_t tb_mult_freq = 0;
#endif

  uint64_t read_timebase() const {
    static const bool wall = std::getenv("NWII_INSTTB") == nullptr;
    if (wall) {
#if defined(__aarch64__)
      if (tb_mult_freq != tb_freq) {
        uint64_t host_freq;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(host_freq));
        tb_mult = (uint64_t)(((unsigned __int128)tb_freq << 32) / host_freq);
        tb_mult_freq = tb_freq;
      }
      return (uint64_t)(((unsigned __int128)(host_ticks() - tb_start_ticks) * tb_mult) >> 32);
#endif
      uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - tb_start)
                        .count();
      return us / 1000000 * tb_freq + us % 1000000 * tb_freq / 1000000;
    }
    return inst_count;
  }

  
  uint64_t dec_value = 0xFFFFFFFF;
  uint64_t dec_written_tb = 0;
  bool dec_irq_pending = false;

  void write_dec(uint32_t v) {
    static const bool sample = std::getenv("NWII_SAMPLE") != nullptr;
    if (sample) {
      static uint64_t n = 0;
      ++n;
      if (n <= 10 || (n % 500) == 0)
        std::cout << "[DEC] mtdec #" << n << " val=" << v << " pc=0x"
                  << std::hex << pc << " lr=0x" << lr << std::dec
                  << " inst=" << inst_count << "\n";
    }
    dec_value = v;
    dec_written_tb = read_timebase();
    dec_irq_pending = (v != 0xFFFFFFFF);
  }

  uint32_t read_dec() {
    uint64_t elapsed = read_timebase() - dec_written_tb;
    if (elapsed >= dec_value)
      return 0;
    return (uint32_t)(dec_value - elapsed);
  }

  bool dec_expired() {
    return dec_irq_pending && (read_timebase() - dec_written_tb) >= dec_value;
  }

  CPUContext() : gpr{0}, fpr{0.0}, ps1{0.0}, cr{}, pc(0), lr(0), ctr(0), xer(0), 
                 msr(0), fpscr(0), srr0(0), srr1(0), gqr{0}, exception_pc(0), is_running(true), vblank_pending(false) {}

  void queue_callback(uint32_t cb, uint32_t arg1, uint32_t arg2, bool is_irq = false) {
    std::lock_guard<std::mutex> lock(cb_mutex);
    pending_callbacks.push({cb, arg1, arg2, is_irq});
    pending_cb_count.fetch_add(1, std::memory_order_relaxed);
  }

  // Paired-single quantized load/store. The GQR scale is a signed 6-bit
  // exponent (0x3F = -1); dequantize multiplies by 2^-scale, quantize by
  // 2^scale and saturates to the integer type, as the hardware does. The
  // THP video decoder and model code lean on these; the old version called
  // pow() per access and wrapped instead of saturating.
  static const float *psq_scale_table(bool load) {
    static const auto tables = [] {
      struct T { float ld[64], st[64]; } t;
      for (int i = 0; i < 64; ++i) {
        const int s = (i ^ 32) - 32;
        t.ld[i] = std::ldexp(1.0f, -s);
        t.st[i] = std::ldexp(1.0f, s);
      }
      return t;
    }();
    return load ? tables.ld : tables.st;
  }

  double psq_load_element(uint32_t type, float scale, uint32_t a) {
    switch (type) {
    case 0: return mmu.read_f32(a);
    case 4: return (float)mmu.read8(a) * scale;
    case 5: return (float)mmu.read16(a) * scale;
    case 6: return (float)(int8_t)mmu.read8(a) * scale;
    case 7: return (float)(int16_t)mmu.read16(a) * scale;
    default: return 0.0;
    }
  }

  void psq_load(uint32_t frD, uint32_t addr, uint32_t W, uint32_t I) {
    const uint32_t gqr_val = gqr[I];
    const uint32_t ld_type = (gqr_val >> 16) & 0x7;
    const float scale = psq_scale_table(true)[(gqr_val >> 24) & 0x3F];
    const uint32_t elem_size =
        (ld_type == 0) ? 4 : ((ld_type == 4 || ld_type == 6) ? 1 : 2);
    fpr[frD] = psq_load_element(ld_type, scale, addr);
    ps1[frD] = W == 0 ? psq_load_element(ld_type, scale, addr + elem_size) : 1.0;
  }

  void psq_store_element(uint32_t type, float scale, uint32_t a, double val) {
    const float v = (float)val * scale;
    switch (type) {
    case 0: mmu.write_f32(a, (float)val); break;
    case 4: mmu.write8(a, (uint8_t)std::clamp(v, 0.0f, 255.0f)); break;
    case 5: mmu.write16(a, (uint16_t)std::clamp(v, 0.0f, 65535.0f)); break;
    case 6: mmu.write8(a, (uint8_t)(int8_t)std::clamp(v, -128.0f, 127.0f)); break;
    case 7: mmu.write16(a, (uint16_t)(int16_t)std::clamp(v, -32768.0f, 32767.0f)); break;
    default: break;
    }
  }

  void psq_store(uint32_t frS, uint32_t addr, uint32_t W, uint32_t I) {
    const uint32_t gqr_val = gqr[I];
    const uint32_t st_type = gqr_val & 0x7;
    const float scale = psq_scale_table(false)[(gqr_val >> 8) & 0x3F];
    const uint32_t elem_size =
        (st_type == 0) ? 4 : ((st_type == 4 || st_type == 6) ? 1 : 2);
    psq_store_element(st_type, scale, addr, fpr[frS]);
    if (W == 0)
      psq_store_element(st_type, scale, addr + elem_size, ps1[frS]);
  }

  inline void ps_add(uint32_t D, uint32_t A, uint32_t B) {
    fpr[D] = fpr[A] + fpr[B];
    ps1[D] = ps1[A] + ps1[B];
  }
  inline void ps_sub(uint32_t D, uint32_t A, uint32_t B) {
    fpr[D] = fpr[A] - fpr[B];
    ps1[D] = ps1[A] - ps1[B];
  }
  inline void ps_mul(uint32_t D, uint32_t A, uint32_t C) {
    fpr[D] = fpr[A] * fpr[C];
    ps1[D] = ps1[A] * ps1[C];
  }
  inline void ps_madd(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {
    fpr[D] = std::fma(fpr[A], fpr[C], fpr[B]);
    ps1[D] = std::fma(ps1[A], ps1[C], ps1[B]);
  }
  inline void ps_msub(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {
    fpr[D] = std::fma(fpr[A], fpr[C], -fpr[B]);
    ps1[D] = std::fma(ps1[A], ps1[C], -ps1[B]);
  }
  inline void ps_nmadd(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {
    fpr[D] = -std::fma(fpr[A], fpr[C], fpr[B]);
    ps1[D] = -std::fma(ps1[A], ps1[C], ps1[B]);
  }
  inline void ps_nmsub(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {
    fpr[D] = -std::fma(fpr[A], fpr[C], -fpr[B]);
    ps1[D] = -std::fma(ps1[A], ps1[C], -ps1[B]);
  }
  inline void ps_div(uint32_t D, uint32_t A, uint32_t B) {
    fpr[D] = fpr[A] / fpr[B];
    ps1[D] = ps1[A] / ps1[B];
  }
  inline void ps_sum0(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {

    
    double s = fpr[A] + ps1[B];
    double t = ps1[C];
    fpr[D] = (float)s;
    ps1[D] = (float)t;
  }
  inline void ps_sum1(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {
    
    double s = fpr[C];
    double t = fpr[A] + ps1[B];
    fpr[D] = (float)s;
    ps1[D] = (float)t;
  }
  inline void ps_muls0(uint32_t D, uint32_t A, uint32_t C) {
    fpr[D] = fpr[A] * fpr[C];
    ps1[D] = ps1[A] * fpr[C];
  }
  inline void ps_muls1(uint32_t D, uint32_t A, uint32_t C) {
    fpr[D] = fpr[A] * ps1[C];
    ps1[D] = ps1[A] * ps1[C];
  }
  inline void ps_madds0(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {
    fpr[D] = std::fma(fpr[A], fpr[C], fpr[B]);
    ps1[D] = std::fma(ps1[A], fpr[C], ps1[B]);
  }
  inline void ps_madds1(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {
    fpr[D] = std::fma(fpr[A], ps1[C], fpr[B]);
    ps1[D] = std::fma(ps1[A], ps1[C], ps1[B]);
  }
  inline void ps_sel(uint32_t D, uint32_t A, uint32_t C, uint32_t B) {
    fpr[D] = (fpr[A] >= 0.0) ? fpr[C] : fpr[B];
    ps1[D] = (ps1[A] >= 0.0) ? ps1[C] : ps1[B];
  }
  inline void ps_mr(uint32_t D, uint32_t B) {
    fpr[D] = fpr[B];
    ps1[D] = ps1[B];
  }
  inline void ps_neg(uint32_t D, uint32_t B) {
    fpr[D] = -fpr[B];
    ps1[D] = -ps1[B];
  }
  inline void ps_abs(uint32_t D, uint32_t B) {
    fpr[D] = std::abs(fpr[B]);
    ps1[D] = std::abs(ps1[B]);
  }
  inline void ps_nabs(uint32_t D, uint32_t B) {
    fpr[D] = -std::abs(fpr[B]);
    ps1[D] = -std::abs(ps1[B]);
  }

  
  inline void ps_merge00(uint32_t D, uint32_t A, uint32_t B) {
    double a = fpr[A], b = fpr[B];
    fpr[D] = a; ps1[D] = b;
  }
  inline void ps_merge01(uint32_t D, uint32_t A, uint32_t B) {
    double a = fpr[A], b = ps1[B];
    fpr[D] = a; ps1[D] = b;
  }
  inline void ps_merge10(uint32_t D, uint32_t A, uint32_t B) {
    double a = ps1[A], b = fpr[B];
    fpr[D] = a; ps1[D] = b;
  }
  inline void ps_merge11(uint32_t D, uint32_t A, uint32_t B) {
    double a = ps1[A], b = ps1[B];
    fpr[D] = a; ps1[D] = b;
  }
  inline void ps_cmpu0(uint32_t crD, uint32_t A, uint32_t B) {
    bool un = std::isnan(fpr[A]) || std::isnan(fpr[B]);
    cr[crD].lt = !un && (fpr[A] < fpr[B]);
    cr[crD].gt = !un && (fpr[A] > fpr[B]);
    cr[crD].eq = !un && (fpr[A] == fpr[B]);
    cr[crD].so = un;
  }
  inline void ps_cmpo0(uint32_t crD, uint32_t A, uint32_t B) {
    bool un = std::isnan(fpr[A]) || std::isnan(fpr[B]);
    cr[crD].lt = !un && (fpr[A] < fpr[B]);
    cr[crD].gt = !un && (fpr[A] > fpr[B]);
    cr[crD].eq = !un && (fpr[A] == fpr[B]);
    cr[crD].so = un;
  }
  inline void ps_cmpu1(uint32_t crD, uint32_t A, uint32_t B) {
    bool un = std::isnan(ps1[A]) || std::isnan(ps1[B]);
    cr[crD].lt = !un && (ps1[A] < ps1[B]);
    cr[crD].gt = !un && (ps1[A] > ps1[B]);
    cr[crD].eq = !un && (ps1[A] == ps1[B]);
    cr[crD].so = un;
  }
  inline void ps_cmpo1(uint32_t crD, uint32_t A, uint32_t B) {
    bool un = std::isnan(ps1[A]) || std::isnan(ps1[B]);
    cr[crD].lt = !un && (ps1[A] < ps1[B]);
    cr[crD].gt = !un && (ps1[A] > ps1[B]);
    cr[crD].eq = !un && (ps1[A] == ps1[B]);
    cr[crD].so = un;
  }
};

void hle_set_ipc_arm_msg(uint32_t req_addr);
void micro_interpret(CPUContext& ctx, uint32_t opcode, uint32_t pc);

bool interpret_one(CPUContext& ctx);
void interpret_step(CPUContext& ctx);
// A function was re-entered at an address that is not one of its resume
// points: logs it and falls back to interpret_step.
void reentry_miss(CPUContext& ctx, uint32_t func_start);
void add_recompiled_range(uint32_t start, uint32_t end);
bool in_recompiled_code(uint32_t pc);

extern bool g_trace_calls;
void trace_call(uint32_t func_addr, CPUContext& ctx);




void note_null_call(uint32_t site, uint32_t lr);

} 
} 
