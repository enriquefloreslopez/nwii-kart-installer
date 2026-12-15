// Host implementation of the AX auxiliary-bus reverb callback (the standard
// "AXFX" reverb a game installs on an aux bus).
//
// Written from the effect's published description, not from the guest code:
// a Schroeder-style reverb (M. R. Schroeder, "Natural sounding artificial
// reverberation", 1962; the topology Freeverb also uses) with
//
//   input x ->  early reflections: feedback comb ER (delay la, gain gER)
//          \->  optional predelay P (delay lb)
//                -> two parallel feedback combs C1, C2 (gains g1, g2), summed
//                -> allpass AP1 (gain g)
//                -> one-pole low-pass  y = (1 - k) u + k y[-1]   (damping k)
//                -> allpass AP2 (gain g)
//   wet = mix * erLevel * ER_out + mix * tailLevel * AP2_out
//   aux bus <- wet * outGain      optional send bus <- wet * sendGain
//
// Feedback comb:  out = buf[n];  buf[n] = in + gain * out.
// Allpass (Schroeder form): w = in + g * buf[n];  out = buf[n] - g * w;
//                           buf[n] = w.
//
// The callback is called once per 3 ms AX frame with 96 int32 samples per
// channel for the three channels (left, right, surround), r3 = the bus
// buffers, r4 = the effect state. All delay memory and the per-channel filter
// state live in guest RAM (the game allocates them), so this function only
// has to follow the state block's layout, described in kState below. Samples
// are single-precision floats internally, products and sums rounded to float
// one at a time (no fused multiply-add), like the console's FPU.
//
// Returns false, so the guest routine runs instead, when a buffer is not in
// plain RAM or a delay index is out of range.

#include "runtime/cpu_context.h"
#include "runtime/env.h"
#include "runtime/game_abi.h"
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using nwii::runtime::CPUContext;

// Products and sums are rounded separately, never fused into one
// multiply-add (the console's paired-single FPU does not fuse these).
#pragma clang fp contract(off)

namespace {

constexpr int kFrame = 96;   // samples per channel per call
constexpr int kChannels = 3; // L, R, S

// Byte offsets in the effect state block (r4).
namespace kState {
constexpr uint32_t erLine = 0;        // u32[3]  early-reflection comb buffers
constexpr uint32_t erPos = 12;        // u32     read/write index
constexpr uint32_t erLen = 16;        // u32     length (samples)
constexpr uint32_t erGain = 24;       // f32     comb feedback
constexpr uint32_t preLine = 28;      // u32[3]  predelay buffers
constexpr uint32_t prePos = 40;       // u32
constexpr uint32_t preLen = 44;       // u32     0 = no predelay
constexpr uint32_t combLine = 52;     // {u32 c1, u32 c2}[3]
constexpr uint32_t comb1Pos = 76;     // u32
constexpr uint32_t comb2Pos = 80;     // u32
constexpr uint32_t comb1Len = 84;     // u32
constexpr uint32_t comb2Len = 88;     // u32
constexpr uint32_t comb1Gain = 100;   // f32
constexpr uint32_t comb2Gain = 104;   // f32
constexpr uint32_t apLine = 108;      // {u32 ap1, u32 ap2}[3]
constexpr uint32_t ap1Pos = 132;      // u32
constexpr uint32_t ap2Pos = 136;      // u32
constexpr uint32_t ap1Len = 140;      // u32
constexpr uint32_t ap2Len = 144;      // u32
constexpr uint32_t apGain = 156;      // f32
constexpr uint32_t lpState = 160;     // f32[3]  low-pass memory per channel
constexpr uint32_t lpCoef = 172;      // f32     damping k
constexpr uint32_t busy = 176;        // u32     nonzero: skip this frame (bit 1 cleared)
constexpr uint32_t erLevel = 208;     // f32
constexpr uint32_t tailLevel = 212;   // f32
constexpr uint32_t extraIn = 216;     // u32     optional second input bus (3 pointers)
constexpr uint32_t sendBus = 220;     // u32     optional send bus (3 pointers)
constexpr uint32_t outGain = 224;     // f32
constexpr uint32_t sendGain = 228;    // f32
constexpr uint32_t size = 232;
} // namespace kState

// Two single-precision constants of the game's small-data area (r2 relative):
// unity and the wet mix level.
constexpr int32_t kSdaUnity = -27160;
constexpr int32_t kSdaMix = -27156;

bool plain_ram(uint32_t a) {
  const uint32_t phys = a & 0x3FFFFFFFu;
  return phys >= 0x100u && (phys >> 25) != 6u;
}

// Big-endian guest memory accessors.
struct Ram {
  uint8_t *base;
  uint8_t *at(uint32_t a) const { return base + (a & 0x3FFFFFFFu); }
  uint32_t u32(uint32_t a) const {
    uint32_t v;
    std::memcpy(&v, at(a), 4);
    return __builtin_bswap32(v);
  }
  void put_u32(uint32_t a, uint32_t v) const {
    v = __builtin_bswap32(v);
    std::memcpy(at(a), &v, 4);
  }
  float f32(uint32_t a) const {
    const uint32_t v = u32(a);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
  }
  void put_f32(uint32_t a, float f) const {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    put_u32(a, v);
  }
};

// A circular buffer of big-endian floats in guest RAM, accessed at one
// running position that moves one sample per call of advance().
class DelayLine {
public:
  DelayLine() = default;
  DelayLine(uint8_t *data, uint32_t length, uint32_t pos)
      : data_(data), len_(length), pos_(pos) {}
  float read() const {
    uint32_t v;
    std::memcpy(&v, data_ + 4 * pos_, 4);
    v = __builtin_bswap32(v);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
  }
  void write(float f) const {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    v = __builtin_bswap32(v);
    std::memcpy(data_ + 4 * pos_, &v, 4);
  }
  void advance() {
    if (++pos_ == len_)
      pos_ = 0;
  }

private:
  uint8_t *data_ = nullptr;
  uint32_t len_ = 1, pos_ = 0;
};

// Feedback comb: returns the delayed signal, stores input + gain * delayed.
inline float comb(DelayLine &d, float in, float gain) {
  const float out = d.read();
  const float fb = out * gain;
  d.write(in + fb);
  return out;
}

// Schroeder allpass.
inline float allpass(DelayLine &d, float in, float g) {
  const float z = d.read();
  const float w = in + z * g;
  d.write(w);
  return z - w * g;
}

// float -> int32 sample: truncation toward zero, saturating.
inline int32_t to_sample(float f) {
  if (f != f)
    return 0;
  if (f >= 2147483648.0f)
    return INT32_MAX;
  if (f <= -2147483648.0f)
    return INT32_MIN;
  return static_cast<int32_t>(f);
}

// The effect's parameters for one call, read from the state block.
struct Params {
  bool predelay;
  float erFeedback, comb1, comb2, ap, damp, undamp, erMix, tailMix, out, send;
  uint32_t erLen, preLen, c1Len, c2Len, a1Len, a2Len;
  uint32_t erPos, prePos, c1Pos, c2Pos, a1Pos, a2Pos;
};

bool reverb_frame(CPUContext &ctx) {
  using namespace kState;
  if (!(nwii::runtime::kNoWatch || !nwii::runtime::g_watch_addr))
    return false;
  const uint32_t buses = ctx.gpr[3], st = ctx.gpr[4], sda = ctx.gpr[2];
  if (!plain_ram(buses) || !plain_ram(st) || !plain_ram(sda + kSdaUnity))
    return false;
  const Ram ram{ctx.mmu.base_};

  // A frame flagged busy (parameters being changed) is passed through
  // untouched; the flag's bit 1 is acknowledged.
  if (const uint32_t flag = ram.u32(st + busy)) {
    ram.put_u32(st + busy, flag & ~2u);
    return true;
  }

  const uint32_t extra = ram.u32(st + extraIn), send = ram.u32(st + sendBus);
  if ((extra && !plain_ram(extra)) || (send && !plain_ram(send)))
    return false;

  Params p;
  p.preLen = ram.u32(st + preLen);
  p.predelay = p.preLen != 0;
  p.erLen = ram.u32(st + erLen);
  p.c1Len = ram.u32(st + comb1Len);
  p.c2Len = ram.u32(st + comb2Len);
  p.a1Len = ram.u32(st + ap1Len);
  p.a2Len = ram.u32(st + ap2Len);
  p.erPos = ram.u32(st + erPos);
  p.prePos = ram.u32(st + prePos);
  p.c1Pos = ram.u32(st + comb1Pos);
  p.c2Pos = ram.u32(st + comb2Pos);
  p.a1Pos = ram.u32(st + ap1Pos);
  p.a2Pos = ram.u32(st + ap2Pos);
  if (p.erPos >= p.erLen || p.c1Pos >= p.c1Len || p.c2Pos >= p.c2Len ||
      p.a1Pos >= p.a1Len || p.a2Pos >= p.a2Len || (p.predelay && p.prePos >= p.preLen))
    return false;

  const float unity = ram.f32(sda + kSdaUnity), mix = ram.f32(sda + kSdaMix);
  p.erFeedback = ram.f32(st + erGain);
  p.comb1 = ram.f32(st + comb1Gain);
  p.comb2 = ram.f32(st + comb2Gain);
  p.ap = ram.f32(st + apGain);
  p.damp = ram.f32(st + lpCoef);
  p.undamp = unity - p.damp;
  p.erMix = mix * ram.f32(st + erLevel);
  p.tailMix = mix * ram.f32(st + tailLevel);
  p.out = ram.f32(st + outGain);
  p.send = send ? ram.f32(st + sendGain) : 0.0f;

  // Validate every buffer of every channel before touching any.
  struct Chan {
    uint32_t bus, extra, send, er, pre, c1, c2, a1, a2;
  } ch[kChannels];
  for (int c = 0; c < kChannels; ++c) {
    Chan &k = ch[c];
    k.bus = ram.u32(buses + 4 * c);
    k.extra = extra ? ram.u32(extra + 4 * c) : 0;
    k.send = send ? ram.u32(send + 4 * c) : 0;
    k.er = ram.u32(st + erLine + 4 * c);
    k.pre = ram.u32(st + preLine + 4 * c);
    k.c1 = ram.u32(st + combLine + 8 * c);
    k.c2 = ram.u32(st + combLine + 8 * c + 4);
    k.a1 = ram.u32(st + apLine + 8 * c);
    k.a2 = ram.u32(st + apLine + 8 * c + 4);
    const bool ok = plain_ram(k.bus) && (!extra || plain_ram(k.extra)) &&
                    (!send || plain_ram(k.send)) && plain_ram(k.er) &&
                    (!p.predelay || plain_ram(k.pre)) && plain_ram(k.c1) &&
                    plain_ram(k.c2) && plain_ram(k.a1) && plain_ram(k.a2);
    if (!ok)
      return false;
  }

  // Every bus is read before any is written (buses may alias).
  float input[kChannels][kFrame];
  int32_t wetOut[kChannels][kFrame], wetSend[kChannels][kFrame];
  for (int c = 0; c < kChannels; ++c)
    for (int i = 0; i < kFrame; ++i) {
      uint32_t s = ram.u32(ch[c].bus + 4 * i);
      if (extra) // the second bus is mixed in as integers
        s += ram.u32(ch[c].extra + 4 * i);
      input[c][i] = static_cast<float>(static_cast<int32_t>(s));
    }

  for (int c = 0; c < kChannels; ++c) {
    const Chan &k = ch[c];
    DelayLine er(ram.at(k.er), p.erLen, p.erPos);
    DelayLine pre;
    if (p.predelay)
      pre = DelayLine(ram.at(k.pre), p.preLen, p.prePos);
    DelayLine c1(ram.at(k.c1), p.c1Len, p.c1Pos), c2(ram.at(k.c2), p.c2Len, p.c2Pos);
    DelayLine a1(ram.at(k.a1), p.a1Len, p.a1Pos), a2(ram.at(k.a2), p.a2Len, p.a2Pos);
    float lp = ram.f32(st + lpState + 4 * c);

    const float *x = input[c];
    for (int i = 0; i < kFrame; ++i) {
      const float in = x[i];
      const float early = comb(er, in, p.erFeedback);
      float delayed = in;
      if (p.predelay) {
        delayed = pre.read();
        pre.write(in);
      }
      const float combs = comb(c1, delayed, p.comb1) + comb(c2, delayed, p.comb2);
      const float diffused = allpass(a1, combs, p.ap);
      lp = p.undamp * diffused + p.damp * lp;
      const float tail = allpass(a2, lp, p.ap);
      const float wet = early * p.erMix + tail * p.tailMix;

      wetOut[c][i] = to_sample(wet * p.out);
      if (send)
        wetSend[c][i] = to_sample(wet * p.send);

      er.advance();
      if (p.predelay)
        pre.advance();
      c1.advance();
      c2.advance();
      a1.advance();
      a2.advance();
    }
    ram.put_f32(st + lpState + 4 * c, lp);
  }

  for (int c = 0; c < kChannels; ++c)
    for (int i = 0; i < kFrame; ++i)
      ram.put_u32(ch[c].bus + 4 * i, static_cast<uint32_t>(wetOut[c][i]));
  if (send)
    for (int c = 0; c < kChannels; ++c)
      for (int i = 0; i < kFrame; ++i)
        ram.put_u32(ch[c].send + 4 * i, static_cast<uint32_t>(wetSend[c][i]));

  // All channels share the positions: move them on by one frame.
  ram.put_u32(st + erPos, (p.erPos + kFrame) % p.erLen);
  if (p.predelay)
    ram.put_u32(st + prePos, (p.prePos + kFrame) % p.preLen);
  ram.put_u32(st + comb1Pos, (p.c1Pos + kFrame) % p.c1Len);
  ram.put_u32(st + comb2Pos, (p.c2Pos + kFrame) % p.c2Len);
  ram.put_u32(st + ap1Pos, (p.a1Pos + kFrame) % p.a1Len);
  ram.put_u32(st + ap2Pos, (p.a2Pos + kFrame) % p.a2Len);
  return true;
}

#if defined(__clang__) && !defined(_MSC_VER)
// NWII_AXFX_CHECK=1 (Mario Kart Wii): run the guest routine through the game
// library, keep what it wrote, restore every region it may write, run
// reverb_frame on the same inputs and count differing bytes. A line every 500
// calls.
constexpr uint32_t kGuestReverbRMCE01 = 0x8012B790;

bool reverb_check(CPUContext &ctx) {
  using namespace kState;
  static bool inside = false;
  const NwiiGameApi *game = nwii_game();
  if (inside || !game || !game->axfx_reverb_8012B790 || ctx.pc != kGuestReverbRMCE01)
    return false;
  const Ram ram{ctx.mmu.base_};
  const uint32_t buses = ctx.gpr[3], st = ctx.gpr[4];
  if (!plain_ram(buses) || !plain_ram(st) || ram.u32(st + busy) != 0)
    return false;

  struct Region {
    uint32_t addr, size;
    std::vector<uint8_t> saved, guest;
  };
  std::vector<Region> regions;
  auto watch = [&](uint32_t a, uint32_t words) {
    if (a && words && plain_ram(a))
      regions.push_back({a, 4 * words, {}, {}});
  };
  watch(st, size / 4);
  const uint32_t extra = ram.u32(st + extraIn), send = ram.u32(st + sendBus);
  for (int c = 0; c < kChannels; ++c) {
    watch(ram.u32(buses + 4 * c), kFrame);
    if (extra)
      watch(ram.u32(extra + 4 * c), kFrame);
    if (send)
      watch(ram.u32(send + 4 * c), kFrame);
    watch(ram.u32(st + erLine + 4 * c), ram.u32(st + erLen));
    if (ram.u32(st + preLen))
      watch(ram.u32(st + preLine + 4 * c), ram.u32(st + preLen));
    watch(ram.u32(st + combLine + 8 * c), ram.u32(st + comb1Len));
    watch(ram.u32(st + combLine + 8 * c + 4), ram.u32(st + comb2Len));
    watch(ram.u32(st + apLine + 8 * c), ram.u32(st + ap1Len));
    watch(ram.u32(st + apLine + 8 * c + 4), ram.u32(st + ap2Len));
  }
  for (auto &r : regions)
    r.saved.assign(ram.at(r.addr), ram.at(r.addr) + r.size);

  const auto gpr = ctx.gpr;
  const auto fpr = ctx.fpr;
  const auto ps1 = ctx.ps1;
  const uint32_t lr = ctx.lr, ctr = ctx.ctr;
  inside = true;
  game->axfx_reverb_8012B790(&ctx);
  inside = false;
  for (auto &r : regions) {
    r.guest.assign(ram.at(r.addr), ram.at(r.addr) + r.size);
    std::memcpy(ram.at(r.addr), r.saved.data(), r.size);
  }
  ctx.gpr = gpr;
  ctx.fpr = fpr;
  ctx.ps1 = ps1;
  ctx.lr = lr;
  ctx.ctr = ctr;
  ctx.pc = kGuestReverbRMCE01;
  reverb_frame(ctx);

  static uint64_t calls = 0, bad_calls = 0, bad_bytes = 0;
  bool bad = false;
  for (auto &r : regions) {
    const uint8_t *now = ram.at(r.addr);
    for (uint32_t i = 0; i < r.size; ++i)
      if (now[i] != r.guest[i]) {
        ++bad_bytes;
        bad = true;
      }
  }
  bad_calls += bad;
  if (++calls % 500 == 0)
    std::printf("[AXFX] check calls=%llu mismatched_calls=%llu mismatched_bytes=%llu regions=%zu\n",
                (unsigned long long)calls, (unsigned long long)bad_calls,
                (unsigned long long)bad_bytes, regions.size());
  return true;
}
#endif

} // namespace

extern "C" bool nw_native_AXFXReverbProcess(CPUContext &ctx) {
#if defined(__clang__) && !defined(_MSC_VER)
  static const bool check = NWII_GETENV("NWII_AXFX_CHECK") != nullptr;
  if (check)
    return reverb_check(ctx);
#endif
  return reverb_frame(ctx);
}
