// Host implementations of four 3x4 matrix helpers that games call through
// the Wii's public matrix API (PSMTXConcat, PSMTXCopy, PSMTXMultVec,
// PSMTXIdentity). Written from the definitions of the operations:
//
//   A matrix is 3 rows x 4 columns of big-endian floats, row-major; column 3
//   is the translation, and the implicit fourth row is (0, 0, 0, 1).
//   Concat:  AB = A * B, so AB[r][c] = sum_k A[r][k] B[k][c], plus A[r][3]
//            in the translation column.
//   MultVec: d[r] = M[r][0] x + M[r][1] y + M[r][2] z + M[r][3].
//   Copy:    D = S.     Identity: M = [I | 0].
//
// Hooked at the function entry by the recompiler's native_math pass. Each
// returns false (the guest body then runs) when an operand is not plain RAM
// or GQR0 does not describe plain floats.
//
// Rounding. The recompiler models a paired-single register as two doubles
// and rounds to single precision only when it stores, and its multiply-adds
// are fused. These helpers must give the same bits as the guest body for
// replays and ghosts to stay deterministic, so the sums follow the evaluation
// order paired-single code uses for these operations (as in any public PS
// matrix library): Concat accumulates k = 0, 1, 2 by fused multiply-adds and
// handles columns 2 and 3 as one pair whose translation term is A[r][3]
// times the constant pair (0, 1); MultVec forms the pairs
// (M0 x + M2 z, M1 y + M3) and adds them. Checked against the previous
// implementation on random and special inputs by tests/native_mtx_test.cpp.

#include "runtime/cpu_context.h"
#include <cmath>
#include <cstdint>
#include <cstring>

using nwii::runtime::CPUContext;

namespace {

// Guest memory view: plain RAM only (no MMIO, not the null page).
struct Guest {
  CPUContext &ctx;

  static bool plain(uint32_t addr) {
    const uint32_t phys = addr & 0x3FFFFFFFu;
    return phys >= 0x100u && (phys >> 25) != 6u;
  }
  uint8_t *ptr(uint32_t addr) const { return ctx.mmu.base_ + (addr & 0x3FFFFFFFu); }

  // Reads n floats (widened to double, as a register would hold them).
  void load(uint32_t addr, double *dst, int n) const {
    const uint8_t *p = ptr(addr);
    for (int i = 0; i < n; ++i) {
      uint32_t bits;
      std::memcpy(&bits, p + 4 * i, 4);
      bits = __builtin_bswap32(bits);
      float f;
      std::memcpy(&f, &bits, 4);
      dst[i] = f;
    }
  }
  // Writes n values, each rounded to single precision.
  void store(uint32_t addr, const double *src, int n) const {
    uint8_t *p = ptr(addr);
    for (int i = 0; i < n; ++i) {
      const float f = static_cast<float>(src[i]);
      uint32_t bits;
      std::memcpy(&bits, &f, 4);
      bits = __builtin_bswap32(bits);
      std::memcpy(p + 4 * i, &bits, 4);
    }
  }
};

// GQR0 must be the plain-float quantisation (load and store type 0), and no
// memory watchpoint may be armed (it needs the guest accessors).
bool fast_path_ok(const CPUContext &ctx) {
  const bool float_gqr = (ctx.gqr[0] & 0x00070007u) == 0;
  const bool no_watch = nwii::runtime::kNoWatch || !nwii::runtime::g_watch_addr;
  return float_gqr && no_watch;
}

struct Mtx34 {
  double m[3][4];
};

} // namespace

extern "C" {

// PSMTXConcat(const Mtx a, const Mtx b, Mtx ab): r3 = a, r4 = b, r5 = ab.
bool nw_native_PSMTXConcat(CPUContext &ctx) {
  const Guest g{ctx};
  const uint32_t pa = ctx.gpr[3], pb = ctx.gpr[4], pab = ctx.gpr[5];
  if (!fast_path_ok(ctx) || !Guest::plain(pa) || !Guest::plain(pb) || !Guest::plain(pab))
    return false;

  Mtx34 a, b, ab;
  g.load(pa, &a.m[0][0], 12);
  g.load(pb, &b.m[0][0], 12);

  // The implicit fourth row of B, as the constant pair the translation
  // column pair is multiplied by: (0, 1) for columns (2, 3).
  static const double kRow3[4] = {0.0, 0.0, 0.0, 1.0};

  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 4; ++c) {
      // Each step is (row of B) times (scalar of A) plus the sum so far,
      // the operand order of the paired-single "scalar" forms; it decides
      // which NaN comes out when both operands are NaN.
      double acc = b.m[0][c] * a.m[r][0];
      acc = std::fma(b.m[1][c], a.m[r][1], acc);
      acc = std::fma(b.m[2][c], a.m[r][2], acc);
      if (c >= 2) // columns 2-3 form one pair with the (0, 1) row
        acc = std::fma(kRow3[c], a.m[r][3], acc);
      ab.m[r][c] = acc;
    }
  }
  g.store(pab, &ab.m[0][0], 12);
  return true;
}

// PSMTXCopy(const Mtx src, Mtx dst): r3 = src, r4 = dst. Goes through float
// registers like the guest version (a signalling NaN comes out quiet).
bool nw_native_PSMTXCopy(CPUContext &ctx) {
  const Guest g{ctx};
  const uint32_t ps = ctx.gpr[3], pd = ctx.gpr[4];
  if (!fast_path_ok(ctx) || !Guest::plain(ps) || !Guest::plain(pd))
    return false;
  Mtx34 t;
  g.load(ps, &t.m[0][0], 12);
  g.store(pd, &t.m[0][0], 12);
  return true;
}

// PSMTXMultVec(const Mtx m, const Vec *src, Vec *dst): r3 = m, r4 = src,
// r5 = dst. dst = M * (x, y, z, 1).
bool nw_native_PSMTXMultVec(CPUContext &ctx) {
  const Guest g{ctx};
  const uint32_t pm = ctx.gpr[3], ps = ctx.gpr[4], pd = ctx.gpr[5];
  if (!fast_path_ok(ctx) || !Guest::plain(pm) || !Guest::plain(ps) || !Guest::plain(pd))
    return false;

  Mtx34 m;
  double v[3];
  g.load(pm, &m.m[0][0], 12);
  g.load(ps, v, 3);

  double d[3];
  for (int r = 0; r < 3; ++r) {
    const double *row = m.m[r];
    const double even = std::fma(row[2], v[2], row[0] * v[0]); // M0 x + M2 z
    const double odd = std::fma(row[3], 1.0, row[1] * v[1]);   // M1 y + M3
    d[r] = static_cast<float>(even + odd);                     // pair sum, single
  }
  g.store(pd, d, 3);
  return true;
}

// PSMTXIdentity(Mtx m): r3 = m.
bool nw_native_PSMTXIdentity(CPUContext &ctx) {
  const Guest g{ctx};
  const uint32_t pm = ctx.gpr[3];
  if (!fast_path_ok(ctx) || !Guest::plain(pm))
    return false;
  Mtx34 id{};
  for (int i = 0; i < 3; ++i)
    id.m[i][i] = 1.0;
  g.store(pm, &id.m[0][0], 12);
  return true;
}

} // extern "C"
