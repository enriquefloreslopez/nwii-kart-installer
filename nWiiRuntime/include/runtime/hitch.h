// hitch.h: NWII_HITCHLOG=1, per-frame cost counters printed as one [HITCH]
// line for every frame over 50 ms (start to start of Render). Counters are
// atomics: the RTT wait and FIFO throttle run on the game thread, the rest on
// the GL thread. Disabled, each probe is one test of a function-local static
// (the env file is loaded after namespace-scope statics run).
// Definitions in src/hle/gx/gl_counters.cpp.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace nwii::hitch {

bool read_env();
inline bool enabled() {
    static const bool on = read_env();
    return on;
}

struct Counters {
    std::atomic<uint32_t> shaders{0};      // programs created (compile+link or binary)
    std::atomic<uint32_t> shader_bins{0};  // of those, from the binary cache
    std::atomic<uint64_t> shader_us{0};
    std::atomic<uint32_t> shader_flush{0}; // 1024-program cap: all deleted
    std::atomic<uint32_t> packloads{0};    // texture-pack replacements uploaded
    std::atomic<uint64_t> pack_bytes{0};
    std::atomic<uint64_t> pack_us{0};      // GL-thread time (read if sync + upload)
    std::atomic<uint32_t> pack_queued{0};  // read requests handed to the I/O thread
    std::atomic<uint32_t> repl_evict{0};   // replacements released (budget)
    std::atomic<uint32_t> decodes{0};      // regular GX decodes + uploads
    std::atomic<uint64_t> decode_us{0};
    std::atomic<uint32_t> texclears{0};    // TextureCache::clear() (full re-decode)
    std::atomic<uint32_t> rttwaits{0};
    std::atomic<uint64_t> rtt_us{0};
    std::atomic<uint64_t> throttle_us{0};  // game thread held at the FIFO watermark
    std::atomic<uint64_t> render_us{0};    // Render() of the frame
};

extern Counters g;

inline uint64_t now_us() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline void add(std::atomic<uint32_t>& c, uint32_t n = 1) {
    if (enabled()) c.fetch_add(n, std::memory_order_relaxed);
}
inline void add64(std::atomic<uint64_t>& c, uint64_t n) {
    if (enabled()) c.fetch_add(n, std::memory_order_relaxed);
}

// Adds the scope's duration to a counter (nothing when disabled).
struct Scope {
    std::atomic<uint64_t>* acc;
    uint64_t t0;
    explicit Scope(std::atomic<uint64_t>& a) : acc(enabled() ? &a : nullptr), t0(acc ? now_us() : 0) {}
    ~Scope() {
        if (acc) acc->fetch_add(now_us() - t0, std::memory_order_relaxed);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

// Called at the start of every Render(), before nwii::glc::frame_end():
// closes the previous frame (prints when over 50 ms) and resets the counters.
void frame_boundary(size_t cmds);

}  // namespace nwii::hitch
