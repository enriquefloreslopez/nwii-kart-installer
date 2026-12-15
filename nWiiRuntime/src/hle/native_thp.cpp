// Native replacement for the THP SDK's THPVideoDecode.
//
//   s32 THPVideoDecode(void* file, void* tileY, void* tileU, void* tileV,
//                      void* work);
//
// The guest version parses the frame's JPEG markers, then decodes it with a
// paired-single IDCT through the locked cache and DMAs each 16-line MCU row
// into the three I8 textures. Emulated, that is the bulk of the main menu's
// frame time on the tablet (four videos play there at once). This does the
// same decode natively (thp_decode.cpp) and writes the textures directly;
// the texture cache hashes texel memory, so it sees the new frame the same
// way it saw the DMA'd one.
//
// The decode runs on two host worker threads (written with Gemini): the call
// copies the frame, queues it and returns, so the menus' videos no longer
// take a quarter of the game thread (which then missed its audio deadlines).
// Texture lookups wait for a pending decode of their texels
// (nwii::thp::WaitPending). NWII_THPSYNC=1: decode on the game thread.
//
// Return values follow the SDK: 0 on success, 0x19 no file, 0x1B a missing
// output plane, 0x1A no work buffer, 3 no SOI, 11 unexpected marker. The
// work buffer and the locked cache are not used.

#include "runtime/cpu_context.h"
#include "runtime/thp_async.h"
#include "thp_decode.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#ifdef __ANDROID__
#include <SDL_log.h>
#endif

using nwii::runtime::CPUContext;

namespace nwii::thp {
std::atomic<int> g_thp_pending{0};
}

namespace {

struct PendingJobInfo {
    uint64_t id;
    uint32_t y_paddr, y_len;
    uint32_t u_paddr, u_len;
    uint32_t v_paddr, v_len;
};

struct THPJob {
    uint64_t id;
    std::vector<uint8_t> frame_data;
    uint8_t* y;
    uint8_t* u;
    uint8_t* v;
    size_t w;
    size_t h;
};

std::mutex g_thp_mutex;
std::condition_variable g_thp_cv;
std::deque<THPJob> g_work_queue;
std::vector<PendingJobInfo> g_pending_jobs;
std::vector<std::thread> g_workers;
bool g_workers_started = false;
bool g_stop = false;
uint64_t g_next_job_id = 1;

uint64_t g_calls = 0;
double g_total_ms = 0;
uint32_t g_seen_dims[16] = {};

bool is_sync_mode() {
    static const bool sync = []() {
        const char* env = std::getenv("NWII_THPSYNC");
        return env && std::strcmp(env, "1") == 0;
    }();
    return sync;
}

// Guest RAM pointer for `vaddr` and the bytes left in its region (MEM1 or
// MEM2), or nullptr outside RAM.
uint8_t* guest_span(CPUContext& ctx, uint32_t vaddr, size_t& avail) {
    const uint32_t paddr = vaddr & 0x3FFFFFFF;
    uint8_t* p = ctx.mmu.ram_ptr(paddr, 1);
    if (!p) return nullptr;
    avail = paddr < 0x10000000u ? nwii::runtime::MMU::kMem1Size - paddr
                                : 0x10000000u + nwii::runtime::MMU::kMem2Size - paddr;
    return p;
}

void log_line(const char* msg) {
    std::fprintf(stderr, "%s\n", msg);
    std::fflush(stderr);
#ifdef __ANDROID__
    SDL_Log("%s", msg);
#endif
}

void log_decode_stats(size_t w, size_t h, double ms) {
    g_total_ms += ms;
    g_calls++;
    const uint32_t dims = uint32_t(w << 16 | h);
    bool first_of_size = true;
    for (uint32_t& s : g_seen_dims) {
        if (s == dims) { first_of_size = false; break; }
        if (s == 0) { s = dims; break; }
    }
    if (g_calls == 1 || first_of_size || g_calls % 600 == 0) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "[THP] native decode #%llu %zux%zu, avg %.2f ms",
                      (unsigned long long)g_calls, w, h, g_total_ms / double(g_calls));
        log_line(buf);
    }
}

inline bool RangesOverlap(uint32_t a_start, uint32_t a_len, uint32_t b_start, uint32_t b_len) {
    if (a_len == 0 || b_len == 0) return false;
    const uint64_t a_end = uint64_t(a_start) + a_len;
    const uint64_t b_end = uint64_t(b_start) + b_len;
    return (uint64_t(a_start) < b_end) && (uint64_t(b_start) < a_end);
}

inline bool JobOverlaps(const PendingJobInfo& job, uint32_t paddr, uint32_t bytes) {
    return RangesOverlap(job.y_paddr, job.y_len, paddr, bytes) ||
           RangesOverlap(job.u_paddr, job.u_len, paddr, bytes) ||
           RangesOverlap(job.v_paddr, job.v_len, paddr, bytes);
}

void WorkerLoop() {
    while (true) {
        THPJob job;
        {
            std::unique_lock<std::mutex> lock(g_thp_mutex);
            g_thp_cv.wait(lock, [] { return !g_work_queue.empty() || g_stop; });
            if (g_stop && g_work_queue.empty()) {
                return;
            }
            job = std::move(g_work_queue.front());
            g_work_queue.pop_front();
        }

        const auto t0 = std::chrono::steady_clock::now();
        nwii::thp::FrameDecoder decoder;
        if (decoder.parse(job.frame_data.data(), job.frame_data.size()) == 0) {
            decoder.decode(job.y, job.u, job.v);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

        {
            std::lock_guard<std::mutex> lock(g_thp_mutex);
            log_decode_stats(job.w, job.h, ms);

            for (auto it = g_pending_jobs.begin(); it != g_pending_jobs.end(); ++it) {
                if (it->id == job.id) {
                    g_pending_jobs.erase(it);
                    break;
                }
            }
            nwii::thp::g_thp_pending.fetch_sub(1, std::memory_order_release);
        }
        g_thp_cv.notify_all();
    }
}

void EnsureWorkersStartedLocked() {
    if (g_workers_started) return;
    g_workers_started = true;
    for (int i = 0; i < 2; ++i) {
        g_workers.emplace_back(WorkerLoop);
    }
}

struct PoolCleanup {
    ~PoolCleanup() {
        {
            std::lock_guard<std::mutex> lock(g_thp_mutex);
            g_stop = true;
        }
        g_thp_cv.notify_all();
        for (auto& t : g_workers) {
            if (t.joinable()) {
                t.join();
            }
        }
    }
} g_pool_cleanup;

} // namespace

namespace nwii::thp {

void WaitPendingImpl(uint32_t paddr, uint32_t bytes) {
    std::unique_lock<std::mutex> lock(g_thp_mutex);
    g_thp_cv.wait(lock, [&] {
        for (const auto& job : g_pending_jobs) {
            if (JobOverlaps(job, paddr, bytes)) {
                return false;
            }
        }
        return true;
    });
}

void WaitAll() {
    if (g_thp_pending.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::unique_lock<std::mutex> lock(g_thp_mutex);
    g_thp_cv.wait(lock, [] {
        return g_pending_jobs.empty();
    });
}

} // namespace nwii::thp

extern "C" void THPVideoDecodeNative(CPUContext& ctx) {
    const uint32_t file = ctx.gpr[3], tile_y = ctx.gpr[4], tile_u = ctx.gpr[5],
                   tile_v = ctx.gpr[6], work = ctx.gpr[7];
    if (!file) { ctx.gpr[3] = 0x19; return; }
    if (!tile_y || !tile_u || !tile_v) { ctx.gpr[3] = 0x1B; return; }
    if (!work) { ctx.gpr[3] = 0x1A; return; }

    size_t avail = 0;
    const uint8_t* src = guest_span(ctx, file, avail);
    if (!src) { ctx.gpr[3] = 3; return; }

    nwii::thp::FrameDecoder parse_decoder;
    const int err = parse_decoder.parse(src, avail);
    if (err) {
        static int reports = 0;
        if (reports++ < 8) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "[THP] native decode: frame at 0x%08x rejected (%d)", file, err);
            log_line(buf);
        }
        ctx.gpr[3] = uint32_t(err);
        return;
    }

    const size_t w = size_t(parse_decoder.width()), h = size_t(parse_decoder.height());
    size_t ay = 0, au = 0, av = 0;
    uint8_t* y = guest_span(ctx, tile_y, ay);
    uint8_t* u = guest_span(ctx, tile_u, au);
    uint8_t* v = guest_span(ctx, tile_v, av);
    if (!y || !u || !v || ay < w * h || au < w * h / 4 || av < w * h / 4) {
        ctx.gpr[3] = 0x1B;
        return;
    }

    if (is_sync_mode()) {
        const auto t0 = std::chrono::steady_clock::now();
        parse_decoder.decode(y, u, v);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        log_decode_stats(w, h, ms);
        ctx.gpr[3] = 0;
        return;
    }

    const uint32_t py = tile_y & 0x3FFFFFFF;
    const uint32_t pu = tile_u & 0x3FFFFFFF;
    const uint32_t pv = tile_v & 0x3FFFFFFF;
    const uint32_t len_y = uint32_t(w * h);
    const uint32_t len_u = uint32_t(w * h / 4);
    const uint32_t len_v = uint32_t(w * h / 4);

    // How much of the frame to copy for the worker. THP scan data is not
    // byte-stuffed, so an FF D9 can appear inside it: cutting at the first
    // one left the bottom of the picture undecoded (green video panels in
    // the menus). The frame header before the video data holds each
    // component's size (video first; 8 bytes of frame sizes, then one word
    // per component, so the video size sits 4 or 8 bytes before it). The
    // true size ends in FF D9. Otherwise copy a generous window: extra bytes
    // after the frame are harmless.
    size_t copy_len = std::min(avail, size_t(512 * 1024));
    {
        const uint32_t pfile = file & 0x3FFFFFFF;
        for (uint32_t back : {4u, 8u, 12u}) {
            if ((pfile & 0x0FFFFFFF) < back) break;
            const uint8_t* q = src - back;
            const size_t n = size_t(q[0]) << 24 | size_t(q[1]) << 16 | size_t(q[2]) << 8 | q[3];
            if (n >= 16 && n <= avail && src[n - 2] == 0xFF && src[n - 1] == 0xD9) {
                copy_len = n;
                break;
            }
        }
    }
    std::vector<uint8_t> frame_data(src, src + copy_len);

    {
        std::unique_lock<std::mutex> lock(g_thp_mutex);
        EnsureWorkersStartedLocked();

        // Wait for any pending job whose output ranges overlap this job's outputs.
        g_thp_cv.wait(lock, [&] {
            for (const auto& pending : g_pending_jobs) {
                if (JobOverlaps(pending, py, len_y) ||
                    JobOverlaps(pending, pu, len_u) ||
                    JobOverlaps(pending, pv, len_v)) {
                    return false;
                }
            }
            return true;
        });

        const uint64_t job_id = g_next_job_id++;
        PendingJobInfo info{job_id, py, len_y, pu, len_u, pv, len_v};
        g_pending_jobs.push_back(info);

        THPJob job{job_id, std::move(frame_data), y, u, v, w, h};
        g_work_queue.push_back(std::move(job));

        nwii::thp::g_thp_pending.fetch_add(1, std::memory_order_release);
    }

    g_thp_cv.notify_all();
    ctx.gpr[3] = 0;
}
