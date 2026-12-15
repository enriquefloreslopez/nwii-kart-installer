#include <ctime>
#if defined(_WIN32) && !defined(CLOCK_THREAD_CPUTIME_ID)
// Thread CPU time is measured on Android only; Windows reports zero.
#define CLOCK_THREAD_CPUTIME_ID 3
static inline int clock_gettime(int, struct timespec *t) {
  t->tv_sec = 0;
  t->tv_nsec = 0;
  return 0;
}
#endif

#include "runtime/env.h"
#include <map>
#if defined(__ANDROID__)
#include <malloc.h>
#endif
#include <unordered_set>
#include <memory>
#include <unordered_map>
#include "runtime/cpu_context.h"

namespace nwii::runtime { extern CPUContext *g_ctx_ptr; extern uint64_t g_parse_ring_base; void GX_CaptureStats(uint64_t out[4]); }
#if defined(_MSC_VER) && !defined(__clang__)
#define __builtin_prefetch(...) ((void)0)
#endif

#include "runtime/gx/fifo_parser.h"
#include "runtime/gx/renderer.h"
#include "runtime/hw/hw.h"
#include "runtime/gx_state.h"
#include "runtime/cpu_context.h"
#include <iostream>
#include <cstdlib>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#if defined(__ANDROID__) || defined(__linux__)
#include <unistd.h>
#endif
#include <unordered_map>
#include <memory>
#include <iterator>
#include <deque>
#include <chrono>
#include <cstring>
#include "runtime/pack_frame.h"
#include "runtime/tex_snap.h"
#include "runtime/thp_async.h"
#include "runtime/hitch.h"

using namespace nwii::runtime;
using namespace nwii::runtime::gx;

GXState nwii::runtime::gx::g_state = {};

static std::unique_ptr<nwii::runtime::gx::IRenderer> g_renderer = nullptr;
static void* g_window = nullptr;

void GX_SetWindow(void* window) { g_window = window; }

void GX_Init() {
    g_renderer = nwii::runtime::gx::IRenderer::Create();
    if (g_renderer) g_renderer->Initialize(nullptr);
}

namespace nwii::runtime {
    extern MMU* g_mmu;
}

std::mutex g_fifo_mutex;
// The GX FIFO between the game thread (the only writer: every guest thread
// runs on it) and the GX thread (the only reader): a ring with a read and a
// write pointer, like the console's FIFO in RAM. No lock per write: the
// game used to take a mutex and grow a vector for every word it sent (~6%
// of its time in a race).
namespace {
constexpr size_t kRingSize = 4u << 20; // power of two
constexpr size_t kRingMask = kRingSize - 1;
uint8_t* const s_ring = new uint8_t[kRingSize];
std::atomic<uint64_t> s_ring_w{0}; // written by the game thread
std::atomic<uint64_t> s_ring_r{0}; // written by the GX thread
uint64_t s_ring_w_local = 0;       // game thread's write position
// Ring position up to which the GX thread has parsed and decoded the FIFO,
// published while the game thread waits on it after a small RTT copy.
std::atomic<uint64_t> s_parsed_w{0};
std::atomic<bool> s_rtt_req{false};  // the game thread waits on s_parsed_w
std::atomic<bool> s_rtt_parse_only{false};  // ...for parsing only, no eager decode
} // namespace
static inline size_t ring_fill() {
    return (size_t)(s_ring_w.load(std::memory_order_acquire) -
                    s_ring_r.load(std::memory_order_acquire));
}

// Display lists are read out of guest RAM when the FIFO is parsed, which is
// long after the game issued the call -- and the game double-buffers those
// buffers, so by then the bytes can already belong to the next frame. The
// GXCallDisplayList seam copies them at the moment of the call; the parser
// takes the copy when one exists.
static std::mutex g_dl_snap_mtx;
// Shared, so the parser takes a reference instead of a copy; a buffer nobody
// else holds is reused for the next snapshot of the same list.
static std::unordered_map<uint64_t, std::shared_ptr<std::vector<uint8_t>>> g_dl_snap;

namespace nwii::runtime {
void GX_DL_Snapshot(uint32_t addr, uint32_t size) {
    if (!nwii::runtime::g_mmu || size == 0 || size > (8u << 20)) return;
    const uint64_t key = ((uint64_t)(addr & 0x1FFFFFFF) << 24) ^ size;
    std::shared_ptr<std::vector<uint8_t>> buf;
    {
        std::lock_guard<std::mutex> lk(g_dl_snap_mtx);
        auto it = g_dl_snap.find(key);
        if (it != g_dl_snap.end() && it->second.use_count() == 1) {
            buf = std::move(it->second);
            g_dl_snap.erase(it);
        }
    }
    if (!buf) buf = std::make_shared<std::vector<uint8_t>>();
    buf->resize(size);
    if (const uint8_t* p = nwii::runtime::g_mmu->get_ptr(0x80000000u | (addr & 0x1FFFFFFF)))
        std::memcpy(buf->data(), p, size);
    else
        for (uint32_t i = 0; i < size; ++i) (*buf)[i] = nwii::runtime::g_mmu->read8(addr + i);
    std::lock_guard<std::mutex> lk(g_dl_snap_mtx);
    // Bounded by bytes too: lists go up to 8 MB each (counted on insert).
    static size_t s_snap_bytes = 0;
    if (g_dl_snap.size() > 1024 || s_snap_bytes > (64u << 20)) {
        g_dl_snap.clear();
        s_snap_bytes = 0;
    }
    s_snap_bytes += size;
    g_dl_snap[key] = std::move(buf);
}

std::shared_ptr<const std::vector<uint8_t>> GX_DL_Fetch(uint32_t addr, uint32_t size) {
    std::lock_guard<std::mutex> lk(g_dl_snap_mtx);
    auto it = g_dl_snap.find(((uint64_t)(addr & 0x1FFFFFFF) << 24) ^ size);
    if (it == g_dl_snap.end() || it->second->size() != size) return nullptr;
    return it->second;
}
} // namespace nwii::runtime


static std::vector<nwii::runtime::gx::GXCommand> s_carry;
// Set when a frame went over the vertex budget; the GX thread then returns
// the freed memory to the system (the tablet has 1.8 GB of RAM in all).
static bool s_big_frame = false;
// s_carry size, for the game thread's FIFO throttle (wgp_throttle).
static std::atomic<size_t> s_carry_backlog{0};
namespace nwii::runtime::hle {
extern std::atomic<size_t> g_tex_cache_bytes;
extern std::atomic<size_t> g_tex_cache_count;
}
// The pipeline slots, for the [GXMEM] line (read on the GX thread, which
// owns the slots it is not handing to the renderer; sizes only, racy is ok).
static std::vector<nwii::runtime::gx::GXCommand>* s_slots_stats = nullptr;
namespace nwii::runtime::gx { void GXParserMemStats(std::ostream& os); }

uint64_t g_stat_frames = 0;
uint64_t g_stat_xfb_copies = 0; // every copy to XFB, including frames the renderer skipped
uint64_t g_stat_draws = 0;


uint64_t g_stat_parse_us = 0;
uint64_t g_stat_render_us = 0;

void GX_GetClearColor(unsigned char rgba[4]) {
    rgba[0] = (unsigned char)(g_state.clearAR & 0xFF);
    rgba[1] = (unsigned char)(g_state.clearGB >> 8);
    rgba[2] = (unsigned char)(g_state.clearGB & 0xFF);
    rgba[3] = (unsigned char)(g_state.clearAR >> 8);
}

void GX_GetXfb(uint32_t* addr, unsigned* w, unsigned* h, unsigned* stride) {
    *addr   = g_state.xfbAddr;
    *w      = g_state.xfbW;
    *h      = g_state.xfbH;
    *stride = g_state.xfbStride;
}

// Drains the FIFO written by the game and parses it onto s_carry. False when
// the game wrote nothing new.
static std::vector<uint8_t> s_parse_buf;
// NWII_LATEDECODE=1: decode draws when the frame is taken, as before.
// (Read on first use: namespace-scope statics run before files/env is loaded.)
static bool EagerDecode() {
    static const bool v = NWII_GETENV("NWII_LATEDECODE") == nullptr;
    return v;
}
static std::shared_ptr<const std::vector<uint8_t>> s_pass_buf; // this pass's bytes
static bool ParsePendingImpl() {
    bool drained = false;
    uint64_t r = 0;
    size_t n = 0;
    {
        // At most 768 KB per pass. The FIFO holds display-list calls
        // (9 bytes each, expanded by the parser), so a few MB of it became
        // over a million commands at once at the race intro -- hundreds of
        // MB for a moment, and Android killed the app. In passes,
        // CompactCarry() drops the skipped frames' draws between them.
        static constexpr size_t kChunk = 768u << 10;
        r = s_ring_r.load(std::memory_order_relaxed);
        const uint64_t w = s_ring_w.load(std::memory_order_acquire);
        n = (size_t)(w - r);
        if (n > kChunk) n = kChunk;
        if (n) {
            // A new buffer per pass: the leftover of the last one, then the
            // ring's bytes. Draws point into it instead of copying their
            // vertex bytes.
            auto chunk = std::make_shared<std::vector<uint8_t>>();
            chunk->reserve(s_parse_buf.size() + n);
            chunk->insert(chunk->end(), s_parse_buf.begin(), s_parse_buf.end());
            const size_t at = (size_t)(r & kRingMask);
            const size_t first = std::min(n, kRingSize - at);
            chunk->insert(chunk->end(), s_ring + at, s_ring + at + first);
            if (first < n)
                chunk->insert(chunk->end(), s_ring, s_ring + (n - first));
            s_ring_r.store(r + n, std::memory_order_release);
            s_pass_buf = std::move(chunk);
            drained = true;
        }
    }
    if (!drained || !s_pass_buf) return false;

    auto t0 = std::chrono::steady_clock::now();
    // Straight into s_carry (it keeps its capacity); what is left unparsed
    // (an incomplete command) waits in s_parse_buf for the next pass.
    {
        nwii::runtime::g_parse_ring_base = r - s_parse_buf.size();
        const size_t used = nwii::runtime::gx::FifoParser::ParseShared(s_pass_buf, s_carry);
        nwii::runtime::g_parse_ring_base = ~0ull;
        s_parse_buf.assign(s_pass_buf->begin() + used, s_pass_buf->end());
        s_pass_buf.reset();
    }
    auto t1 = std::chrono::steady_clock::now();
    g_stat_parse_us +=
        std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();

    static const bool s_sample = NWII_GETENV("NWII_SAMPLE") != nullptr;
    if (s_sample && !s_parse_buf.empty()) {
        static size_t last_size = 0;
        static int stuck_ticks = 0, dumps = 0;
        if (s_parse_buf.size() == last_size) {
            if (++stuck_ticks == 60 && dumps < 8) {
                dumps++;
                stuck_ticks = 0;
                std::cout << "[GX] stalled remainder " << std::dec
                          << s_parse_buf.size() << " bytes, head:" << std::hex;
                for (size_t i = 0; i < s_parse_buf.size() && i < 24; i++)
                    std::cout << " " << (unsigned)s_parse_buf[i];
                std::cout << std::dec << "\n";
            }
        } else {
            last_size = s_parse_buf.size();
            stuck_ticks = 0;
        }
    }

    if (s_parse_buf.size() > (4u << 20))
        s_parse_buf.clear();

    

    // "sometimes only Press any button" frames. Dolphin has no such boundary

    
    
    return drained;
}

// Of the commands s_carry[0..upto] (frames being skipped), which still
// matter: no draws, and of the state only the last write of each register
// (XF: of each range). Registers whose writes act (TLUT loads, texture
// preloads, pixel-format changes, tokens) are all kept, in order.
static void SkippedKeepFlags(int upto, std::vector<uint8_t>& keep) {
    keep.assign(upto + 1, 0);
    bool bp_seen[256] = {}, cp_seen[256] = {};
    static std::unordered_set<uint32_t> xf_seen;
    xf_seen.clear();
    for (int i = upto; i >= 0; --i) {
        const auto &c = s_carry[i];
        using T = nwii::runtime::gx::GXCommandType;
        if (c.type == T::BPRegister) {
            const uint8_t r = (uint8_t)c.reg;
            const bool acts = r == 0x43 || (r >= 0x45 && r <= 0x48) ||
                              (r >= 0x60 && r <= 0x67);
            // The skipped frames' last write of 0x52 is their copy to the XFB:
            // replayed at the start of the next frame it blitted the already
            // cleared EFB (a black display copy that the final one overwrote;
            // the 2P flash detector counted ~700 of them) and cleared it
            // again. NWII_KEEPSKIPDISP=1 keeps it as before.
            static const bool s_keep_disp = NWII_GETENV("NWII_KEEPSKIPDISP") != nullptr;
            if (r == 0x52 && (c.val & 0x4000) && !s_keep_disp) {
                bp_seen[r] = true;
                continue;
            }
            if (acts || !bp_seen[r]) {
                bp_seen[r] = true;
                keep[i] = 1;
            }
        } else if (c.type == T::CPRegister) {
            const uint8_t r = (uint8_t)c.reg;
            if (!cp_seen[r]) {
                cp_seen[r] = true;
                keep[i] = 1;
            }
        } else if (c.type == T::XFRegister) {
            const uint32_t key = (uint32_t)c.reg << 16 | (uint32_t)(c.payload.size() & 0xFFFF);
            if (xf_seen.insert(key).second) keep[i] = 1;
        }
    }
}

static inline bool IsFrameEnd(const nwii::runtime::gx::GXCommand& c) {
    return c.type == nwii::runtime::gx::GXCommandType::BPRegister && c.reg == 0x52 &&
           (c.val & 0x4000);
}

// Whether the pending commands with no copy to the XFB yet should lose their
// draws (the race loading screen draws for seconds without one). Only after
// 300 ms without a frame end, or past a hard cap: a single 2P split-screen
// frame is 60-90k commands, so the old fixed 50k limit dropped the draws of
// the frame being built -- the first viewport's (black top half) or all of
// them (black frame) -- whenever the GX thread fell a little behind.
// NWII_OLDNOEND=1: the old rule (any time past 50k).
static std::chrono::steady_clock::time_point s_last_frame_end_seen;
static bool DropUnendedDraws(size_t carry) {
    if (carry <= 50000) return false;
    static const bool s_old = NWII_GETENV("NWII_OLDNOEND") != nullptr;
    if (s_old || carry > 400000) return true;
    return std::chrono::steady_clock::now() - s_last_frame_end_seen > std::chrono::milliseconds(300);
}

// Keeps s_carry bounded while the renderer is behind (both pipeline slots
// busy, so no frame is taken): all complete frames but the newest are
// reduced to their state, as TakeFrame does when it skips them. Without
// this, with the Mali GPU slow at the race intro, the pending commands grew
// past two million (~180 MB) and Android killed the app.
static void CompactCarry() {
    if (s_carry.size() < 20000) return;
    int last = -1, prev = -1, ends = 0;
    for (size_t i = 0; i < s_carry.size(); ++i)
        if (IsFrameEnd(s_carry[i])) {
            prev = last;
            last = (int)i;
            ++ends;
        }
    if (last >= 0) s_last_frame_end_seen = std::chrono::steady_clock::now();
    if (last < 0 && DropUnendedDraws(s_carry.size())) {
        // No copy to the XFB at all yet: the draws go, the state stays.
        static int s_logged = 0;
        if (s_logged++ < 8)
            std::cout << "[GX] compact: no frame end in " << s_carry.size()
                      << " commands, draws dropped\n";
        size_t w = 0;
        for (size_t i = 0; i < s_carry.size(); ++i) {
            if (s_carry[i].type == nwii::runtime::gx::GXCommandType::DrawPrimitive)
                continue;
            if (w != i) s_carry[w] = std::move(s_carry[i]);
            ++w;
        }
        s_carry.erase(s_carry.begin() + w, s_carry.end());
        if (s_carry.size() > 50000) {
            static std::vector<uint8_t> keep_all;
            SkippedKeepFlags((int)s_carry.size() - 1, keep_all);
            size_t w2 = 0;
            for (size_t i = 0; i < s_carry.size(); ++i) {
                if (!keep_all[i]) continue;
                if (w2 != i) s_carry[w2] = std::move(s_carry[i]);
                ++w2;
            }
            s_carry.erase(s_carry.begin() + w2, s_carry.end());
        }
        return;
    }
    if (prev < 0) return;
    static std::vector<uint8_t> keep;
    SkippedKeepFlags(prev, keep);
    size_t w = 0, skipped_ends = 0;
    for (size_t i = 0; i < s_carry.size(); ++i) {
        if ((int)i <= prev && !keep[i]) {
            if (IsFrameEnd(s_carry[i])) ++skipped_ends;
            continue;
        }
        if (w != i) s_carry[w] = std::move(s_carry[i]);
        ++w;
    }
    s_carry.erase(s_carry.begin() + w, s_carry.end());
    g_stat_xfb_copies += skipped_ends; // frame ends that will never be scanned
    if (s_carry.capacity() > 262144 && s_carry.size() < 65536)
        s_carry.shrink_to_fit();
}

// Moves the newest complete frame (up to its copy to the XFB) from s_carry
// into `frame` and decodes its draws. Older complete frames lose their draws
// (frame skip). False when no frame has ended yet.
static bool TakeFrame(std::vector<nwii::runtime::gx::GXCommand>& frame) {
    int last_frame_end = -1;
    int prev_frame_end = -1; 
    for (size_t i = 0; i < s_carry.size(); ++i) {
        const auto &c = s_carry[i];
        if (c.type == nwii::runtime::gx::GXCommandType::BPRegister &&
            c.reg == 0x52 && (c.val & 0x4000)) {
            prev_frame_end = last_frame_end;
            last_frame_end = (int)i;
            ++g_stat_xfb_copies;
        }
    }
    if (last_frame_end >= 0) s_last_frame_end_seen = std::chrono::steady_clock::now();
    if (last_frame_end < 0) {
        // No copy to the XFB yet. The game can draw for seconds without one
        // (the race loading screen): the pending draws and their vertex
        // snapshots then grew by ~40 MB/s until Android killed the app.
        // Past a cap, drop the draws and keep the state they set, as the
        // frame skip does with stale frames.
        if (DropUnendedDraws(s_carry.size())) {
            static int s_dumped = 0;
            if (s_dumped++ < 3) {
                size_t n[4] = {0, 0, 0, 0};
                std::map<uint32_t, uint32_t> bp;
                for (const auto& c : s_carry) {
                    n[int(c.type) & 3]++;
                    if (c.type == nwii::runtime::gx::GXCommandType::BPRegister) bp[c.reg]++;
                }
                std::cout << "[GX] carry " << s_carry.size() << " bp=" << n[0] << " cp=" << n[1]
                          << " xf=" << n[2] << " draw=" << n[3] << " bp regs:" << std::hex;
                for (auto& [r, k] : bp) std::cout << " " << r << ":" << std::dec << k << std::hex;
                std::cout << std::dec << " 0x52 vals:" << std::hex;
                int shown = 0;
                for (const auto& c : s_carry)
                    if (c.type == nwii::runtime::gx::GXCommandType::BPRegister && c.reg == 0x52 && shown++ < 12)
                        std::cout << " " << c.val;
                std::cout << std::dec << "\n";
            }
            size_t w = 0;
            for (size_t i = 0; i < s_carry.size(); ++i) {
                if (s_carry[i].type == nwii::runtime::gx::GXCommandType::DrawPrimitive)
                    continue;
                if (w != i) s_carry[w] = std::move(s_carry[i]);
                ++w;
            }
            s_carry.erase(s_carry.begin() + w, s_carry.end());
            if (s_carry.size() > 200000)
                s_carry.clear();
            static int s_logged = 0;
            if (s_logged++ < 8)
                std::cout << "[GX] no frame end: dropped pending draws, "
                          << s_carry.size() << " state commands kept\n";
        }
        return false;
    }

    

    

    

    // Skipped frames (up to prev_frame_end) lose their draws, and of their
    // state only the last write of each register (XF: of each range) can
    // still matter. Keeping all of it made the frame after a slow one carry
    // the state of every frame skipped meanwhile -- up to 650k commands,
    // which made it slower again: a spiral that ended with Android killing
    // the app at the race intro. Registers whose writes act (TLUT loads,
    // texture preloads, pixel-format changes, tokens) are all kept, in order.
    static std::vector<uint8_t> keep;
    SkippedKeepFlags(prev_frame_end, keep);
    frame.clear();
    frame.reserve(last_frame_end + 1 - (prev_frame_end + 1) + 4096);
    for (int i = 0; i <= last_frame_end; ++i) {
        auto &c = s_carry[i];
        if (i <= prev_frame_end && !keep[i])
            continue;
        frame.push_back(std::move(c));
    }
    s_carry.erase(s_carry.begin(), s_carry.begin() + last_frame_end + 1);

    // NWII_FRAMESIG: per-frame signature (draw count + TEV colour/konst regs
    // + alpha test). If the WARNING "press" blink exists in our command
    // stream, some field here must alternate between frames.
    static const bool framesig = NWII_GETENV("NWII_FRAMESIG") != nullptr;
    if (framesig && g_stat_frames < 240) {
        size_t draws = 0, verts = 0;
        for (const auto &c : frame)
            if (c.type == nwii::runtime::gx::GXCommandType::DrawPrimitive) {
                draws++;
                verts += c.raw ? c.raw->count : c.vertices.size();
            }
        // Sampled hash of guest MEM1: distinguishes "game logic frozen" from
        // "logic running but the screen is legitimately static".
        uint32_t ramsig = 0;
        if (nwii::runtime::g_mmu) {
            for (uint32_t a = 0x80003000; a < 0x81800000; a += 4096)
                ramsig = ramsig * 33 + nwii::runtime::g_mmu->read32(a);
        }
        // Hash the actual draw payloads and XF matrix payloads: counts alone
        // can't distinguish "static screen" from "animation we drop".
        uint32_t drawsig = 0, xfsig = 0;
        for (const auto &c : frame) {
            if (c.type == nwii::runtime::gx::GXCommandType::DrawPrimitive && c.raw)
                for (size_t i = 0; c.raw->bytes && i < c.raw->nbytes; i += 4)
                    drawsig = drawsig * 33 + c.raw->bytes.get()[i];
            if (c.type == nwii::runtime::gx::GXCommandType::XFRegister)
                for (float f : c.payload) {
                    uint32_t u; std::memcpy(&u, &f, 4);
                    xfsig = xfsig * 33 + u;
                }
        }
        uint32_t tevsig = 0;
        for (int r = 0xE0; r <= 0xE7; r++) tevsig = tevsig * 33 + g_state.bp[r];
        std::cout << "[FRAMESIG] f=" << g_stat_frames << " draws=" << draws
                  << " verts=" << verts << " tev=" << std::hex << tevsig
                  << " draw=" << drawsig << " xf=" << xfsig
                  << " ram=" << ramsig
                  << " alpha=" << g_state.bp[0xF3] << " cmode=" << g_state.bp[0x41]
                  << std::dec << "\n";
    }

    ++g_stat_frames;
    // NWII_NORENDER (experiments): parse only, no decode and no GL, to see
    // how fast the game runs when the renderer costs nothing.
    // NWII_NORENDER=<file>: active while that file exists (checked every
    // 64 frames), so it can be switched on mid-race.
    static const char *s_norender = NWII_GETENV("NWII_NORENDER");
    static bool s_norender_on = false;
    if (s_norender && (g_stat_frames & 63) == 0) {
        std::FILE *f = std::fopen(s_norender, "rb");
        s_norender_on = f != nullptr;
        if (f) std::fclose(f);
    }
    if (s_norender_on) {
        frame.clear();
        return false;
    }
    // Vertex budget. Where the game draws for a while without a copy to the
    // XFB (the race intro), one "frame" gathers the draws of several and
    // reached ~500k vertices: ~75 MB decoded, twice over with two frames in
    // flight, and Android killed the app. Past the budget the oldest draws
    // of the frame are not decoded (they draw nothing).
    {
        // 2P split screen draws ~230k vertices per real frame (two views):
        // at 150k the first viewport's scene was dropped (black top half).
        // NWII_MAXFRAMEVERTS overrides.
        static const size_t kMaxFrameVerts = [] {
            const char *e = NWII_GETENV("NWII_MAXFRAMEVERTS");
            const long v = e ? std::strtol(e, nullptr, 10) : 0;
            // ~140 B per decoded vertex: 640k is ~90 MB per frame at the
            // cap (two frames in flight); real 2P frames stay near 230k but
            // occasionally reached 364k.
            return v > 0 ? (size_t)v : (size_t)640000;
        }();
        size_t verts = 0;
        for (const auto &c : frame)
            if (c.type == nwii::runtime::gx::GXCommandType::DrawPrimitive && c.raw)
                verts += c.raw->count;
        if (verts > kMaxFrameVerts) {
            s_big_frame = true;
            size_t kept = 0, dropped = 0;
            for (size_t i = frame.size(); i-- > 0;) {
                auto &c = frame[i];
                if (c.type != nwii::runtime::gx::GXCommandType::DrawPrimitive || !c.raw)
                    continue;
                if (kept + c.raw->count <= kMaxFrameVerts) {
                    kept += c.raw->count;
                } else {
                    c.raw.reset();
                    ++dropped;
                }
            }
            static int s_logged = 0;
            if (s_logged++ < 8 || (s_logged & 255) == 0)
                std::cout << "[GX] frame of " << verts << " vertices: " << dropped
                          << " oldest draws not drawn\n";
        }
    }
    // Decode only the surviving frame's draws (stale frames' draws were
    // dropped above and their vertices are never built).
    auto d0 = std::chrono::steady_clock::now();
    // Draws are small (~90 000/s in a race) and their snapshots and vertex
    // bytes are cold: prefetch a few draws ahead.
    {
        const size_t nf = frame.size();
        size_t ahead = 0;  // next index to look at for prefetching
        auto prefetch_next = [&]() {  // the next draw not yet prefetched
            for (; ahead < nf; ++ahead) {
                const auto &a = frame[ahead];
                if (a.type != nwii::runtime::gx::GXCommandType::DrawPrimitive || !a.raw) continue;
                const char *r = (const char *)a.raw.get();
                __builtin_prefetch(r);
                __builtin_prefetch(r + 64);
                __builtin_prefetch(r + 128);
                __builtin_prefetch(r + 192);
                __builtin_prefetch(a.raw->bytes.get());
                ++ahead;
                return;
            }
        };
        for (int k = 0; k < 4; ++k) prefetch_next();
        for (size_t i = 0; i < nf; ++i) {
            auto &c = frame[i];
            if (c.type == nwii::runtime::gx::GXCommandType::DrawPrimitive) {
                prefetch_next();
                nwii::runtime::gx::FifoParser::DecodeDraw(c);
                ++g_stat_draws;
            }
        }
    }
    auto d1 = std::chrono::steady_clock::now();
    uint64_t decode_us =
        std::chrono::duration_cast<std::chrono::microseconds>(d1 - d0).count();
    g_stat_parse_us += decode_us;

    // [GXPROF]: once a second, split the drain cost by cause. Prints in
    // headless too (the [STAT] line is window-only), so the 3D-scene
    // bottleneck can be measured without a display.
    {
        namespace fp = nwii::runtime::gx;
        extern uint64_t g_prof_decode_us_accum;
        g_prof_decode_us_accum += decode_us;
        static auto last = std::chrono::steady_clock::now();
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last).count() >= 2) {
            last = now;
            {
                uint64_t cs[4];
                nwii::runtime::GX_CaptureStats(cs);
                std::cout << "[GXCAP] dl=" << cs[0] << " dl_used=" << cs[1] << " indx=" << cs[2]
                          << " indx_used=" << cs[3] << "\n";
            }
            std::cout << "[GXPROF] parse+decode_ms=" << g_stat_parse_us / 1000
                      << " (decode_ms=" << g_prof_decode_us_accum / 1000 << ")"
                      << " draws_snap=" << fp::g_prof_draws
                      << " draw_bytes=" << fp::g_prof_draw_bytes
                      << " dl_calls=" << fp::g_prof_dl_calls
                      << " dl_bytes=" << fp::g_prof_dl_bytes
                      << " dl_ms=" << fp::g_prof_dl_us / 1000
                      << " snap_ms=" << fp::g_prof_snap_us / 1000
                      << " dl_loadindx=" << fp::g_prof_dl_loadindx
                      << " dl_hits=" << fp::g_prof_dl_hits
                      << " unknown=" << fp::g_prof_unknown
                      << " carry=" << s_carry.size()
                      << " buf=" << s_parse_buf.size() << "\n";
            {
                size_t fcmds = 0, fverts = 0, fraw = 0;
                for (const auto& c : frame) {
                    fverts += c.vertices.capacity();
                    if (c.raw && c.raw->bytes) fraw += c.raw->nbytes;
                }
                fcmds = frame.size();
                size_t snaps = 0, snap_bytes = 0;
                {
                    std::lock_guard<std::mutex> lk(g_dl_snap_mtx);
                    snaps = g_dl_snap.size();
                    for (const auto& [k, v] : g_dl_snap) snap_bytes += v->capacity();
                }
                std::cout << "[GXMEM] frame=" << fcmds << "cmds/" << fverts << "verts("
                          << ((fverts * sizeof(nwii::runtime::gx::VertexData)) >> 20) << "MB)/raw"
                          << (fraw >> 20) << "MB carry=" << s_carry.size() << " dlsnap=" << snaps
                          << "/" << (snap_bytes >> 20) << "MB";
                nwii::runtime::gx::GXParserMemStats(std::cout);
                size_t slot_cmds = 0, slot_verts = 0;
                if (s_slots_stats)
                    for (int k = 0; k < 3; ++k) {
                        slot_cmds += s_slots_stats[k].capacity();
                        for (const auto& c : s_slots_stats[k]) slot_verts += c.vertices.capacity();
                    }
                size_t fifo_cap = 0;
                fifo_cap = ring_fill();
                std::cout << " slots=" << slot_cmds << "cmds/" << ((slot_verts * sizeof(nwii::runtime::gx::VertexData)) >> 20)
                          << "MB carrycap=" << s_carry.capacity() << " parsebuf=" << (s_parse_buf.capacity() >> 20)
                          << "MB fifocap=" << (fifo_cap >> 20) << "MB tex="
                          << nwii::runtime::hle::g_tex_cache_count.load() << "/"
                          << (nwii::runtime::hle::g_tex_cache_bytes.load() >> 20) << "MB";
#if defined(__ANDROID__)
                const struct mallinfo mi = mallinfo();
                std::cout << " malloc_used=" << ((size_t)mi.uordblks >> 20) << "MB";
#endif
                std::cout << "\n";
            }
            g_prof_decode_us_accum = 0;
            fp::g_prof_draws = 0;
            fp::g_prof_draw_bytes = 0;
            fp::g_prof_dl_calls = 0;
            fp::g_prof_dl_bytes = 0;
            fp::g_prof_unknown = 0;
            fp::g_prof_dl_us = 0;
            fp::g_prof_snap_us = 0;
            fp::g_prof_dl_loadindx = 0;
            fp::g_prof_dl_hits = 0;
        }
    }

    return true;
}

static void RenderFrame(const std::vector<nwii::runtime::gx::GXCommand>& frame) {
    if (!g_window) return;
    if (!g_renderer) {
        g_renderer = nwii::runtime::gx::IRenderer::Create();
        g_renderer->Initialize(nullptr);
    }
    if (g_renderer) {
        auto r0 = std::chrono::steady_clock::now();
        g_renderer->Render(frame);
        auto r1 = std::chrono::steady_clock::now();
        g_stat_render_us +=
            std::chrono::duration_cast<std::chrono::microseconds>(r1 - r0)
                .count();
    }
}

// Parsing and vertex decoding (pure CPU work, about half of the render
// thread) run on their own thread, a frame ahead of the GL thread, which only
// draws. Three frame slots: the worker fills one, the packer thread packs
// the vertices of the next (PackFrame, renderer_gl.cpp) and the GL thread
// draws the one before; NWII_NOPACKER=1: no packer, frames go straight from
// the worker to the GL thread.
// Every GXCommand is created and destroyed on the worker (their payloads have
// non-atomic shared counts); the GL thread only reads them.
// Indexed vertex arrays are read from guest RAM when a draw is decoded, at
// frame time on this thread -- a frame late. RFL builds each Mii icon's model
// into the same buffers one per frame, so icons got the next Mii's hair
// vertices (shards, holes). After a small RTT copy the game thread asks
// (s_rtt_req) and waits; every pending draw is decoded now, while the arrays
// still hold what it drew with.
static bool ParsePending() {
    const bool got = ParsePendingImpl();
    if (s_rtt_req.load(std::memory_order_acquire)) {
        const uint64_t at = s_ring_r.load(std::memory_order_acquire);
        if (!s_rtt_parse_only.load(std::memory_order_acquire))
            for (auto &c : s_carry)
                if (c.type == nwii::runtime::gx::GXCommandType::DrawPrimitive)
                    nwii::runtime::gx::FifoParser::DecodeDraw(c);
        s_parsed_w.store(at, std::memory_order_release);
    }
    return got;
}

// NWII_GXSYNC=1: parse, decode and draw one after the other on the GL thread.
namespace nwii::runtime::gx {
extern bool g_gx_pipelined;
extern const PackedFrame *g_pack;
extern const GXCommand *g_pack_base;
extern size_t g_pack_n;
}
int g_gx_worker_tid = 0;
namespace {
enum class Slot { Free, Ready, Packed, Drawing, Drawn };
constexpr int kSlots = 3;
std::mutex s_pipe_mu;
std::condition_variable s_pipe_cv;
std::vector<nwii::runtime::gx::GXCommand>* s_slots = nullptr;
Slot s_slot_state[kSlots] = {Slot::Free, Slot::Free, Slot::Free};
uint64_t s_slot_seq[kSlots] = {0, 0, 0};
nwii::runtime::gx::PackedFrame s_packed[kSlots];
uint64_t s_last_packed_seq = 0;
std::atomic<bool> s_worker_stop{false};
std::thread s_worker, s_packer;

void GXWorker() {
#if defined(__ANDROID__) || defined(__linux__)
    g_gx_worker_tid = (int)gettid();
#endif
    uint64_t seq = 0;
    while (!s_worker_stop.load(std::memory_order_relaxed)) {
        const bool got = ParsePending();
        CompactCarry();
        s_carry_backlog.store(s_carry.size(), std::memory_order_relaxed);
        int slot = -1;
        {
            std::lock_guard<std::mutex> lk(s_pipe_mu);
            for (int i = 0; i < kSlots && slot < 0; ++i)
                if (s_slot_state[i] == Slot::Free || s_slot_state[i] == Slot::Drawn) slot = i;
        }
        if (slot >= 0) {
            // The slot is the worker's until it is marked Ready.
            auto& frame = s_slots[slot];
            nwii::runtime::gx::FifoParser::RecycleVertices(frame);
            frame.clear();
            // A huge frame's command array is released, not kept for reuse.
            if (frame.capacity() > 65536)
                std::vector<nwii::runtime::gx::GXCommand>().swap(frame);
            const bool built = TakeFrame(frame);
            s_carry_backlog.store(s_carry.size(), std::memory_order_relaxed);
            if (s_carry.capacity() > 262144 && s_carry.size() < 32768)
                s_carry.shrink_to_fit();
#if defined(__ANDROID__) && defined(M_PURGE)
            {
                // After huge frames, give the allocator's freed pages back
                // (at most once a second): jemalloc keeps them for a while,
                // and on this device that was enough for the low-memory
                // killer.
                static auto s_last_purge = std::chrono::steady_clock::now();
                const auto now = std::chrono::steady_clock::now();
                if (s_big_frame && now - s_last_purge > std::chrono::seconds(1)) {
                    s_big_frame = false;
                    s_last_purge = now;
                    if (s_carry.capacity() > 65536 && s_carry.size() < 4096)
                        s_carry.shrink_to_fit();
                    mallopt(M_PURGE, 0);
                }
            }
#endif
            {
                std::lock_guard<std::mutex> lk(s_pipe_mu);
                s_slot_state[slot] = built ? Slot::Ready : Slot::Free;
                if (built) s_slot_seq[slot] = ++seq;
            }
            if (built) {
                s_pipe_cv.notify_all();
                continue;
            }
        }
        if (!got) {
            std::unique_lock<std::mutex> lk(s_pipe_mu);
            s_pipe_cv.wait_for(lk, std::chrono::microseconds(500));
        }
    }
}
// Packs each Ready frame, strictly in sequence (the packer's XF state carries
// from frame to frame like the GL thread's), then marks it Packed.
void GXPacker() {
    for (;;) {
        int slot = -1;
        {
            std::unique_lock<std::mutex> lk(s_pipe_mu);
            s_pipe_cv.wait(lk, [&] {
                if (s_worker_stop.load(std::memory_order_relaxed)) return true;
                for (int i = 0; i < kSlots; ++i)
                    if (s_slot_state[i] == Slot::Ready && s_slot_seq[i] > s_last_packed_seq &&
                        (slot < 0 || s_slot_seq[i] < s_slot_seq[slot]))
                        slot = i;
                return slot >= 0;
            });
            if (slot < 0) return;  // stopping
        }
        nwii::runtime::gx::PackFrame(s_slots[slot], s_packed[slot]);
        {
            std::lock_guard<std::mutex> lk(s_pipe_mu);
            s_slot_state[slot] = Slot::Packed;
            s_last_packed_seq = s_slot_seq[slot];
        }
        s_pipe_cv.notify_all();
    }
}
} // namespace

uint64_t g_render_us = 0, g_render_cpu_us = 0;

void ProcessGXFifo() {
    static const bool s_sync = NWII_GETENV("NWII_GXSYNC") != nullptr;
    static const bool s_no_packer = NWII_GETENV("NWII_NOPACKER") != nullptr;
    if (s_sync || !g_window) {
        static std::vector<nwii::runtime::gx::GXCommand> frame;
        ParsePending();
        if (TakeFrame(frame)) {
            RenderFrame(frame);
            nwii::runtime::gx::FifoParser::RecycleVertices(frame);
        }
        return;
    }
    if (!s_slots) {
        s_slots = new std::vector<nwii::runtime::gx::GXCommand>[kSlots];
        s_slots_stats = s_slots;
        nwii::runtime::gx::g_gx_pipelined = true;
        s_worker = std::thread(GXWorker);
        if (!s_no_packer)
            s_packer = std::thread(GXPacker);
        std::atexit([] {
            s_worker_stop = true;
            s_pipe_cv.notify_all();
            if (s_worker.joinable()) s_worker.join();
            if (s_packer.joinable()) s_packer.join();
        });
    }
    int slot = -1;
    {
        std::unique_lock<std::mutex> lk(s_pipe_mu);
        const Slot want = s_no_packer ? Slot::Ready : Slot::Packed;
        auto pick = [&] {
            for (int i = 0; i < kSlots; ++i)
                if (s_slot_state[i] == want && (slot < 0 || s_slot_seq[i] < s_slot_seq[slot]))
                    slot = i;
            return slot >= 0;
        };
        // Wait a little for a frame so it is drawn in this display refresh.
        s_pipe_cv.wait_for(lk, std::chrono::milliseconds(12), pick);
        if (slot < 0) return;
        s_slot_state[slot] = Slot::Drawing;
    }
    {
        // Wall and thread-CPU time of the render itself ([LOOP] render_ms).
        const auto r0 = std::chrono::steady_clock::now();
        timespec c0{}, c1{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
        if (!s_no_packer) {
            nwii::runtime::gx::g_pack = &s_packed[slot];
            nwii::runtime::gx::g_pack_base = s_slots[slot].data();
            nwii::runtime::gx::g_pack_n = s_slots[slot].size();
        }
        RenderFrame(s_slots[slot]);
        nwii::runtime::gx::g_pack = nullptr;
        nwii::runtime::gx::g_pack_base = nullptr;
        nwii::runtime::gx::g_pack_n = 0;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
        g_render_cpu_us += uint64_t((c1.tv_sec - c0.tv_sec) * 1000000ll + (c1.tv_nsec - c0.tv_nsec) / 1000);
        g_render_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - r0).count());
    }
    {
        std::lock_guard<std::mutex> lk(s_pipe_mu);
        s_slot_state[slot] = Slot::Drawn;
    }
    s_pipe_cv.notify_all();
}

namespace nwii::texsnap {

std::atomic<int> g_count{0};

namespace {
struct Snap {
    uint32_t addr = 0;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
    std::chrono::steady_clock::time_point expire;
};
std::mutex s_mu;
std::vector<Snap> s_snaps;
// Game-thread state (only touched from NoteBP).
uint32_t s_img0[8] = {};
uint32_t s_copy_size = 0;
bool s_copy_flag = false;
std::vector<std::pair<uint32_t, uint32_t>> s_loads;  // (paddr, bytes) since the last draw-done

uint32_t TexBytes(uint32_t img0) {
    const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 0xF;
    uint32_t bw, bh, bb;  // block size in texels, bytes per block
    switch (fmt) {
    case 0: case 8: case 14: bw = 8; bh = 8; bb = 32; break;  // I4, C4, CMPR
    case 1: case 2: case 9: bw = 8; bh = 4; bb = 32; break;   // I8, IA4, C8
    case 6: bw = 4; bh = 4; bb = 64; break;                   // RGBA8
    default: bw = 4; bh = 4; bb = 32; break;                  // 16-bit formats
    }
    return ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bb;
}

void Purge(std::chrono::steady_clock::time_point now) {
    size_t w = 0;
    for (size_t i = 0; i < s_snaps.size(); ++i)
        if (s_snaps[i].expire > now) s_snaps[w++] = std::move(s_snaps[i]);
    s_snaps.resize(w);
    g_count.store((int)w, std::memory_order_relaxed);
}

void TakeSnapshots() {
    static const bool off = NWII_GETENV("NWII_TEXSNAP") == nullptr;  // opt-in: broke THP
    if (off || s_loads.empty() || !nwii::runtime::g_mmu) return;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(s_mu);
    Purge(now);
    size_t total = 0;
    for (const auto &[addr, n] : s_loads) {
        if (total + n > (512u << 10)) break;
        bool dup = false;
        for (const auto &sn : s_snaps)
            if (sn.addr == addr && sn.bytes->size() >= n && sn.expire > now + std::chrono::milliseconds(900)) dup = true;
        if (dup) continue;
        const uint8_t *p = nwii::runtime::g_mmu->get_ptr(addr);
        if (!p) continue;
        nwii::thp::WaitPending(addr, n);  // a video plane still being decoded
        auto v = std::make_shared<std::vector<uint8_t>>(p, p + n);
        // A newer snapshot of the same address replaces the older one.
        for (auto &sn : s_snaps)
            if (sn.addr == addr) sn.expire = now;
        s_snaps.push_back({addr, std::move(v), now + std::chrono::seconds(1)});
        total += n;
    }
    Purge(now);
    static int logged = 0;
    if (logged++ < 4)
        std::cout << "[TEXSNAP] " << s_loads.size() << " textures, " << total << " bytes\n";
}
}  // namespace

std::shared_ptr<const std::vector<uint8_t>> FindImpl(uint32_t paddr, uint32_t size) {
    std::lock_guard<std::mutex> lk(s_mu);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = s_snaps.rbegin(); it != s_snaps.rend(); ++it)
        if (it->addr == paddr && it->bytes->size() >= size && it->expire > now) return it->bytes;
    return nullptr;
}

void NoteBP(uint32_t reg, uint32_t val) {
    const uint32_t v = val & 0xFFFFFF;
    if (reg == 0x52 && (v & 0x4000)) {
        // On by default (NWII_NOFORCE30=1 turns it off): the game's own 30 fps mode (Dolphin's RMCE01
        // "Force 30 FPS" Gecko code, two byte writes repeated every frame).
        static const bool force30 = NWII_GETENV("NWII_NOFORCE30") == nullptr;
        auto *c = nwii::runtime::g_ctx_ptr;
        if (force30 && c) {
            static bool shown = false;
            if (!shown) {
                shown = true;
                std::cout << "[FORCE30] before: " << std::hex << (int)c->mmu.read8(0x804250D4) << " "
                          << (int)c->mmu.read8(0x8029FD69) << std::dec << "\n";
            }
            c->mmu.write8(0x804250D4, 2);
            c->mmu.write8(0x8029FD69, 2);
        }
    }
    static const bool snap_on = NWII_GETENV("NWII_TEXSNAP") != nullptr;
    if (!snap_on) return;
    if (reg >= 0x88 && reg <= 0x8B) {
        s_img0[reg - 0x88] = v;
    } else if (reg >= 0xA8 && reg <= 0xAB) {
        s_img0[4 + reg - 0xA8] = v;
    } else if ((reg >= 0x94 && reg <= 0x97) || (reg >= 0xB4 && reg <= 0xB7)) {
        const int map = reg <= 0x97 ? reg - 0x94 : 4 + reg - 0xB4;
        const uint32_t addr = v << 5, n = TexBytes(s_img0[map]);
        if (n <= (64u << 10)) {
            bool seen = false;
            for (const auto &l : s_loads) seen |= l.first == addr && l.second == n;
            if (!seen) {
                if (s_loads.size() >= 256) s_loads.erase(s_loads.begin(), s_loads.begin() + 128);
                s_loads.emplace_back(addr, n);
            }
        }
    } else if (reg == 0x4A) {
        s_copy_size = v;
    } else if (reg == 0x52 && !(v & 0x4000)) {
        const uint32_t w = (s_copy_size & 0x3FF) + 1, h = ((s_copy_size >> 10) & 0x3FF) + 1;
        if (w >= 64 && h >= 64 && w <= 256 && h <= 256) s_copy_flag = true;
    } else if ((reg == 0x45 && (v & 0xF) == 2) || reg == 0x47 || reg == 0x48) {
        if (s_copy_flag) TakeSnapshots();
        s_copy_flag = false;
        s_loads.clear();
    }
}

}  // namespace nwii::texsnap

namespace nwii::runtime {

// Waits while the ring is nearly full (the GX thread behind by 4 MB).
// The read position only grows, so an old copy of it understates the free
// space: it is reloaded only when it says the ring is full.
static uint64_t s_ring_r_seen = 0;
static inline void ring_wait_space(size_t need) {
    if (s_ring_w_local + need - s_ring_r_seen <= kRingSize) return;
    for (;;) {
        s_ring_r_seen = s_ring_r.load(std::memory_order_acquire);
        if (s_ring_w_local + need - s_ring_r_seen <= kRingSize) return;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}
static inline void ring_put(uint8_t b) {
    ring_wait_space(1);
    s_ring[s_ring_w_local & kRingMask] = b;
    s_ring_w.store(++s_ring_w_local, std::memory_order_release);
}
static inline void ring_put32(uint32_t v) {
    ring_wait_space(4);
    const size_t at = (size_t)(s_ring_w_local & kRingMask);
    if (at + 4 <= kRingSize) {
        const uint32_t be = __builtin_bswap32(v);
        std::memcpy(s_ring + at, &be, 4);
    } else {
        for (int k = 0; k < 4; ++k)
            s_ring[(s_ring_w_local + k) & kRingMask] = (uint8_t)(v >> (24 - 8 * k));
    }
    s_ring_w_local += 4;
    s_ring_w.store(s_ring_w_local, std::memory_order_release);
}
// Debug switches that need to see every byte (wgp_push's slow path).
static const bool s_wgp_debug = NWII_GETENV("NWII_GXDUMP") || NWII_GETENV("NWII_WGSEG") ||
                                NWII_GETENV("NWII_WGTRACE");

static inline void wgp_push(uint8_t b) {
    if (!s_wgp_debug) { ring_put(b); return; }

    static const char* s_dump_path = NWII_GETENV("NWII_GXDUMP");
    static const char* s_seg_path = NWII_GETENV("NWII_WGSEG");
    if (s_dump_path) {
        static FILE* f = fopen(s_dump_path, "wb");
        static size_t n = 0;
        if (f && n < 4000000) {
            fputc(b, f);
            fflush(f);
            ++n;
        }
    }

    
    if (const char* segp = s_seg_path) {
        static FILE* sf = fopen(segp, "w");
        static uint64_t off = 0;
        static uint32_t last_pc = 0;
        extern CPUContext* g_ctx_ptr;
        uint32_t pc = g_ctx_ptr ? g_ctx_ptr->pc : 0;
        if (sf && pc != last_pc) {
            fprintf(sf, "%llx %x\n", (unsigned long long)off, pc);
            last_pc = pc;
        }
        ++off;
    }

    
    static const bool wgtrace = NWII_GETENV("NWII_WGTRACE") != nullptr;
    if (wgtrace) {
        static int zeros = 0;
        static int logged = 0;
        static uint8_t prev = 0xFF;
        static int vcd_collect = 0;      
        static uint32_t vcd_val = 0;
        static uint8_t vcd_reg = 0;
        extern CPUContext* g_ctx_ptr;
        if (vcd_collect > 0) {
            vcd_val = (vcd_val << 8) | b;
            if (--vcd_collect == 0)
                std::cout << "[WGP] VCD 0x" << std::hex << (unsigned)vcd_reg
                          << " = 0x" << vcd_val << " lr=0x"
                          << (g_ctx_ptr ? g_ctx_ptr->lr : 0) << std::dec << "\n";
        } else if (prev == 0x08 && (b == 0x50 || b == 0x60) && g_ctx_ptr &&
                   (g_ctx_ptr->pc == 0x800bbbac)) {
            vcd_collect = 4; vcd_val = 0; vcd_reg = b;
        }
        prev = b;
        if (b == 0) {
            ++zeros;
        } else {
            if (zeros >= 24 && b >= 0x80 && logged < 16 && g_ctx_ptr) {
                std::cout << "[WGP] draw 0x" << std::hex << (unsigned)b
                          << " after " << std::dec << zeros << " zeros pc=0x"
                          << std::hex << g_ctx_ptr->pc << " lr=0x"
                          << g_ctx_ptr->lr << std::dec << "\n";
                ++logged;
            }
            zeros = 0;
        }
    }
    ring_put(b);
}





static inline bool wgp_redirect(uint8_t b) {
    if (!nwii::runtime::hw::g_wgp_redirect) return false;
    uint32_t base, end, wptr;
    nwii::runtime::hw::pi_fifo_get(base, end, wptr);
    if (base == 0) return false; 
    uint32_t cp_base = nwii::runtime::hw::cp_fifo_base_reg();
    if ((base & 0x1FFFFFFF) == (cp_base & 0x1FFFFFFF))
        return false; 
    if (!nwii::runtime::g_mmu) return false;
    // Physical addresses keep the MEM2 bit (0x10000000): display lists built
    // with GXBeginDisplayList in MEM2 (Mii heads) were written into MEM1 at
    // the same offset, leaving the list empty and corrupting MEM1.
    // Display-list FIFOs are never consumed, so bytes past the end are
    // dropped instead of wrapping: GXFlush's 32 padding zeros (which stay in
    // the hardware gather pipe) wrapped a list that nearly filled its buffer
    // and GXEndDisplayList returned size 0 -- the Mii face mask list.
    const uint32_t limit = (end & 0x1FFFFFFF) + 4;  // end = base + size - 4
    if ((wptr & 0x1FFFFFFF) < limit) {
        nwii::runtime::g_mmu->write8(0x80000000u | (wptr & 0x1FFFFFFFu), b);
        wptr += 1;
    } else if (b != 0) {
        static int n = 0;
        if (n++ < 20)
            printf("[DLOVF] base=%08X end=%08X byte=%02X\n", base, end, b);
    }
    nwii::runtime::hw::pi_fifo_set_wptr(wptr);
    return true;
}

// Draw-done and draw-sync signals, raised when the CPU writes them into the
// FIFO instead of when the render thread parses them. The render thread
// drains the FIFO once per loop iteration (one display refresh, ~17 ms on
// the tablet), so every GXDrawDone waited that long, several times a frame:
// the main menu ran at 5 fps on the tablet (15 on PC) with the game thread
// mostly idle. Nothing here needs the GPU work to have finished (EFB copies
// stay in GL textures), so the signal can go out immediately.
// NWII_LATE_PE=1 restores raising them from the parser.
bool g_pe_early_signal = NWII_GETENV("NWII_LATE_PE") == nullptr;
static bool s_wgp_last_bp = false; // the previous write was the BP opcode 0x61

static inline void wgp_check_pe(uint32_t val) {
    if (!s_wgp_last_bp || !g_pe_early_signal) return;
    s_wgp_last_bp = false;
    const uint32_t reg = val >> 24;
    nwii::texsnap::NoteBP(reg, val);
    // After a render-to-texture copy (64..256 px, not to the XFB) wait until
    // the GX thread has decoded every draw before it, so the game cannot
    // overwrite the vertex arrays those draws read (Mii icons are built one
    // per frame into the same buffers). Bounded so it can never hang.
    static uint32_t s_copy_wh = 0;
    if (reg == 0x4A) {
        s_copy_wh = val & 0xFFFFF;
    } else if (reg == 0x52 && !(val & 0x4000) && EagerDecode()) {
        // Square, up to 192 px (Mii masks and icons): the race's 256x256 and 152x114 copies
        // would serialise the game and GX threads (~5 fps lost).
        const uint32_t w = (s_copy_wh & 0x3FF) + 1, h = ((s_copy_wh >> 10) & 0x3FF) + 1;
        // NWII_RTTWAITALL=1 (diagnostic): wait after every texture copy
        // (2P race: the 608x228 per-viewport copy takes no wait).
        static const bool s_waitall = NWII_GETENV("NWII_RTTWAITALL") != nullptr;
        // NWII_RTTWAITSPLIT=1: also wait at the 2P per-viewport 608x228 copy
        // (camera matrices are read from guest RAM when parsed; if the GX
        // thread lags, player 1's draws may read player 2's matrices).
        // NWII_RTTWAITSPLIT=2: the same wait, parsing only (no eager decode).
        static const int s_waitsplit = [] {
            const char *e = NWII_GETENV("NWII_RTTWAITSPLIT");
            return e ? std::atoi(e) : 0;
        }();
        const bool split = s_waitsplit && w == 608 && h == 228;
        if (s_waitall || split || (w == h && w >= 64 && w <= 192)) {
            const auto t0 = std::chrono::steady_clock::now();
            s_rtt_parse_only.store(split && s_waitsplit == 2, std::memory_order_release);
            s_rtt_req.store(true, std::memory_order_release);
            while (s_parsed_w.load(std::memory_order_acquire) < s_ring_w_local &&
                   std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100))
                std::this_thread::yield();
            s_rtt_req.store(false, std::memory_order_release);
            static int n = 0;
            const long long us = std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - t0).count();
            nwii::hitch::add(nwii::hitch::g.rttwaits);
            nwii::hitch::add64(nwii::hitch::g.rtt_us, (uint64_t)us);
            if (n < 40 && us > 2000) {
                ++n;
                printf("[RTTWAIT] %ux%u waited %lld us%s\n", w, h, us,
                       s_parsed_w.load() < s_ring_w_local ? " TIMEOUT" : "");
            }
        }
    }
    // NWII_SYNCLOG=1 (diagnostic): in 2P (after a 608x228 copy) log the order of
    // copies, draw-done and tokens as the game writes them, 400 events.
    {
        static const bool s_synclog = NWII_GETENV("NWII_SYNCLOG") != nullptr;
        static int s_sl = -1;
        if (s_synclog && (reg == 0x52 || reg == 0x45 || reg == 0x47 || reg == 0x48)) {
            const uint32_t w = (s_copy_wh & 0x3FF) + 1, h = ((s_copy_wh >> 10) & 0x3FF) + 1;
            if (s_sl < 0 && reg == 0x52 && w == 608 && h == 228) s_sl = 0;
            if (s_sl >= 0 && s_sl < 400) {
                ++s_sl;
                printf("[SYNC] %s %ux%u val=%06X ring_w=%llu ring_r=%llu\n",
                       reg == 0x52 ? ((val & 0x4000) ? "DISP" : "COPY") : reg == 0x45 ? "DONE" : "TOKEN",
                       w, h, val, (unsigned long long)s_ring_w_local,
                       (unsigned long long)s_ring_r.load());
            }
        }
    }
    if (reg == 0x45 && (val & 0xF) == 2)
        nwii::runtime::hw::pe_signal_finish();
    else if (reg == 0x47)
        nwii::runtime::hw::pe_signal_token(val & 0xFFFF, false);
    else if (reg == 0x48)
        nwii::runtime::hw::pe_signal_token(val & 0xFFFF, true);
}

// FIFO high watermark. On the console the CPU stalls when the GPU falls
// behind; here nothing did, and where the game outran the GX thread (the race
// intro, ~350k draws/s once the generated code got faster) the FIFO grew by
// ~40 MB/s until Android killed the app. Checked every 4096 writes; waits at
// most 100 ms per check so a stalled consumer cannot hang the game.
// The GX thread parses the FIFO at once, so the backlog mostly sits in its
// parsed-command queue (s_carry): that counts too (about three race frames).
static void wgp_throttle() {
    static uint32_t n = 0;
    if ((++n & 4095) != 0) return;
    const size_t size = ring_fill();
    // Like the console's GX FIFO (a few hundred KB, with the CPU held at the
    // high watermark): 1.5 MB, down to 512 KB.
    if (size < (1536u << 10) && s_carry_backlog.load(std::memory_order_relaxed) < 150000) return;
    static uint64_t s_waits = 0;
    if ((s_waits++ & 1023) == 0)
        std::cout << "[GX] FIFO high watermark: " << size << " bytes, game waits ("
                  << s_waits << ")\n";
    nwii::hitch::Scope hitch_wait(nwii::hitch::g.throttle_us);
    for (int i = 0; i < 100; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (ring_fill() < (512u << 10) &&
            s_carry_backlog.load(std::memory_order_relaxed) < 60000)
            break;
    }
}

// Write-time captures of what the parser would otherwise read from guest RAM
// late. The GX thread parses the FIFO a few ms (up to a frame) after the game
// wrote it; display-list bytes (CALL_DL) and indexed matrix loads (LOAD_INDX)
// were read from RAM only then. In 2P split screen the game rewrites those
// buffers for player 2 right after issuing player 1's commands (no sync in
// between), so player 1's view was drawn with player 2's camera at the race
// start (both halves showing P2). The game thread now copies them as it
// writes the command; the parser takes the copy whose ring position matches.
// NWII_NOCAPTURE=1: read RAM at parse time, as before.
namespace {
struct GxCapture {
    uint64_t pos;  // ring position of the command's opcode byte
    uint32_t addr, size;
    std::shared_ptr<std::vector<uint8_t>> data;
    bool dl;  // CALL_DL list (else LOAD_INDX matrix)
};
std::mutex s_cap_mu;
std::deque<GxCapture> s_caps;
size_t s_cap_bytes = 0;
uint8_t s_cap_op = 0;      // opcode being followed (0x40, 0x20..0x38, 0x08)
int s_cap_n = 0;           // words/bytes of it seen
uint64_t s_cap_pos = 0;
uint32_t s_cap_w0 = 0;
uint8_t s_cap_cpreg = 0;
uint32_t s_gt_arr_base[4] = {0, 0, 0, 0};    // CP 0xAC-0xAF as the game wrote them
uint32_t s_gt_arr_stride[4] = {0, 0, 0, 0};  // CP 0xBC-0xBF
uint64_t s_cap_dl = 0, s_cap_idx = 0, s_cap_hit_dl = 0, s_cap_hit_idx = 0;

bool CaptureOn() {
    static const bool v = NWII_GETENV("NWII_NOCAPTURE") == nullptr;
    return v;
}

void CapturePut(uint64_t pos, uint32_t addr, uint32_t size, bool dl) {
    const uint32_t phys = addr & 0x1FFFFFFF;
    const bool ok = size && size <= (1u << 20) &&
                    (phys + size <= 0x01800000 || (phys >= 0x10000000 && phys + size <= 0x14000000));
    if (!ok || !nwii::runtime::g_mmu) return;
    const uint8_t *src = nwii::runtime::g_mmu->get_ptr(0x80000000u | phys);
    if (!src) return;
    auto buf = std::make_shared<std::vector<uint8_t>>(src, src + size);
    std::lock_guard<std::mutex> lk(s_cap_mu);
    // Bounded: entries the parser never asks for (a false match on vertex
    // data, lists built while the FIFO is redirected) age out.
    while (!s_caps.empty() && (s_caps.size() > 200000 || s_cap_bytes > (48u << 20))) {
        s_cap_bytes -= s_caps.front().size;
        s_caps.pop_front();
    }
    s_cap_bytes += size;
    s_caps.push_back({pos, addr, size, std::move(buf), dl});
}

inline void CaptureByte(uint8_t v, uint64_t pos) {
    if (s_cap_op == 0x08 && s_cap_n == 0) { s_cap_cpreg = v; s_cap_n = 1; return; }
    if (v == 0x40 || v == 0x20 || v == 0x28 || v == 0x30 || v == 0x38 || v == 0x08) {
        s_cap_op = v; s_cap_n = 0; s_cap_pos = pos;
    } else {
        s_cap_op = 0;
    }
}

inline void CaptureWord(uint32_t v) {
    const uint8_t op = s_cap_op;
    if (!op) return;
    if (op == 0x08) {
        if (s_cap_n == 1) {
            if (s_cap_cpreg >= 0xAC && s_cap_cpreg <= 0xAF) s_gt_arr_base[s_cap_cpreg - 0xAC] = v;
            else if (s_cap_cpreg >= 0xBC && s_cap_cpreg <= 0xBF) s_gt_arr_stride[s_cap_cpreg - 0xBC] = v & 0xFF;
        }
        s_cap_op = 0;
    } else if (op == 0x40) {
        if (s_cap_n == 0) { s_cap_w0 = v; s_cap_n = 1; return; }
        CapturePut(s_cap_pos, s_cap_w0, v, true);
        ++s_cap_dl;
        s_cap_op = 0;
    } else {
        const int arr = (op - 0x20) / 8;
        const uint32_t num = ((v >> 12) & 0xF) + 1;
        if (s_gt_arr_base[arr]) {
            CapturePut(s_cap_pos, s_gt_arr_base[arr] + (v >> 16) * s_gt_arr_stride[arr], num * 4, false);
            ++s_cap_idx;
        }
        s_cap_op = 0;
    }
}
} // namespace

// (already inside namespace nwii::runtime)
// Parser side (fifo_parser.cpp): the ring position of the pass buffer's first
// byte while the GX thread parses it (~0 = not a ring pass).
uint64_t g_parse_ring_base = ~0ull;
std::shared_ptr<const std::vector<uint8_t>> GX_CaptureFetch(uint64_t pos, uint32_t addr, uint32_t size) {
    std::lock_guard<std::mutex> lk(s_cap_mu);
    while (!s_caps.empty() && s_caps.front().pos < pos) {
        s_cap_bytes -= s_caps.front().size;
        s_caps.pop_front();
    }
    if (s_caps.empty() || s_caps.front().pos != pos) return nullptr;
    GxCapture c = std::move(s_caps.front());
    s_cap_bytes -= c.size;
    s_caps.pop_front();
    if (c.addr != addr || c.size != size) return nullptr;
    if (c.dl) ++s_cap_hit_dl; else ++s_cap_hit_idx;
    return c.data;
}
void GX_CaptureStats(uint64_t out[4]) {
    out[0] = s_cap_dl; out[1] = s_cap_hit_dl; out[2] = s_cap_idx; out[3] = s_cap_hit_idx;
}

void GX_WGPIPE_Write8(uint8_t val) {
    if (wgp_redirect(val)) { s_cap_op = 0; return; }
    wgp_throttle();
    if (CaptureOn()) CaptureByte(val, s_ring_w_local);
    wgp_push(val);
    s_wgp_last_bp = val == 0x61;
}

void GX_WGPIPE_Write16(uint16_t val) {
    s_cap_op = 0;
    if (wgp_redirect(val >> 8)) { wgp_redirect(val & 0xFF); return; }
    s_wgp_last_bp = false;
    wgp_throttle();
    wgp_push(val >> 8);
    wgp_push(val & 0xFF);
}

void GX_WGPIPE_Write32(uint32_t val) {
    if (wgp_redirect(val >> 24)) {
        wgp_redirect((val >> 16) & 0xFF);
        wgp_redirect((val >> 8) & 0xFF);
        wgp_redirect(val & 0xFF);
        s_cap_op = 0;
        return;
    }
    wgp_throttle();
    if (s_cap_op) CaptureWord(val);
    static const bool s_sample = NWII_GETENV("NWII_SAMPLE") != nullptr;
    if (s_sample) {
        static uint64_t n = 0;
        ++n;
        if (n == 1 || n == 10 || n == 100 || n == 1000 || n == 10000 ||
            (n % 100000) == 0)
            std::cout << "[GX] WGP write32 #" << std::dec << n
                      << " fifo_bytes=" << ring_fill() << "\n";
    }
    if (!s_wgp_debug) {
        ring_put32(val);
    } else {
        wgp_push(val >> 24);
        wgp_push((val >> 16) & 0xFF);
        wgp_push((val >> 8) & 0xFF);
        wgp_push(val & 0xFF);
    }
    if (s_wgp_last_bp) wgp_check_pe(val);
}

void GX_WGPIPE_WriteF32(float val) {
    union { float f; uint32_t i; } u; u.f = val;
    GX_WGPIPE_Write32(u.i);
}

void GX_WGPIPE_WriteF64(double val) {
    union { double d; uint64_t i; } u; u.d = val;
    if (wgp_redirect((u.i >> 56) & 0xFF)) {
        for (int s = 48; s >= 0; s -= 8)
            wgp_redirect((u.i >> s) & 0xFF);
        return;
    }
    s_wgp_last_bp = false;
    s_cap_op = 0;
    for (int s = 56; s >= 0; s -= 8)
        wgp_push((u.i >> s) & 0xFF);
}

} 
uint64_t g_prof_decode_us_accum = 0;
