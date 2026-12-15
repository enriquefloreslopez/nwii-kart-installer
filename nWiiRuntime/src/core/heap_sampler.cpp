// Live-heap sampler (NWII_HEAPSAMPLE=1): replaces the global operator
// new/delete and keeps, for a sample of allocations, the call stack and the
// bytes it stands for. HeapSampleDump() prints the call sites holding the
// most live memory. Built to find what fills the tablet's RAM at the race
// intro: Huawei's Android does not allow malloc debug (wrap.* properties).
//
// Allocations of 64 KB or more are all recorded; smaller ones are sampled
// about once per 1 MB allocated and stand for 1 MB each.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>

#if defined(__ANDROID__) || defined(__linux__)
#include <dlfcn.h>
#include <unwind.h>
#define NWII_HEAPSAMPLE_SUPPORTED 1
#endif

#ifdef NWII_HEAPSAMPLE_SUPPORTED
#include <unistd.h>
extern "C" void HeapSampleDump();
namespace {

constexpr size_t kBig = 64 * 1024;
constexpr size_t kInterval = 1024 * 1024;
constexpr int kDepth = 8;
constexpr size_t kSlots = 1 << 16; // open-addressing table, power of two

struct Rec {
    void* ptr;
    size_t weight;
    uintptr_t pcs[kDepth];
};

Rec* g_tab = nullptr;  // calloc'd, never freed
size_t g_live = 0;
std::mutex g_mu;
std::atomic<int> g_on{0}; // set by HeapSampleEnable()
thread_local bool t_in = false;
size_t g_live_bytes = 0;          // sum of live weights (under g_mu)
size_t g_next_dump = 160u << 20;  // dump when live bytes pass this
std::atomic<bool> g_dump_now{false};
thread_local size_t t_since = 0;


struct BtState {
    uintptr_t* pcs;
    int n;
};
_Unwind_Reason_Code bt_cb(_Unwind_Context* ctx, void* arg) {
    auto* s = (BtState*)arg;
    const uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc == 0) return _URC_END_OF_STACK;
    // Skip this file's frames (record + operator new).
    if (s->n < kDepth) s->pcs[s->n++] = pc;
    return s->n < kDepth ? _URC_NO_REASON : _URC_END_OF_STACK;
}

inline size_t slot_of(void* p) {
    uintptr_t h = (uintptr_t)p;
    h ^= h >> 17;
    h *= 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 40) & (kSlots - 1);
}

void record(void* p, size_t n) {
    size_t weight = 0;
    if (n >= kBig) {
        weight = n;
    } else {
        t_since += n;
        if (t_since < kInterval) return;
        t_since = 0;
        weight = kInterval;
    }
    t_in = true;
    Rec r{};
    r.ptr = p;
    r.weight = weight;
    BtState st{r.pcs, 0};
    _Unwind_Backtrace(bt_cb, &st);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_live < kSlots * 3 / 4) {
            size_t i = slot_of(p);
            while (g_tab[i].ptr && g_tab[i].ptr != (void*)1) i = (i + 1) & (kSlots - 1);
            g_tab[i] = r;
            ++g_live;
            g_live_bytes += weight;
            if (g_live_bytes > g_next_dump) {
                g_next_dump = g_live_bytes + (64u << 20);
                g_dump_now = true;
            }
        }
    }
    t_in = false;
    if (g_dump_now.exchange(false)) {
        std::printf("[HEAP] new high, from thread %d:\n", (int)gettid());
        HeapSampleDump();
    }
}

void forget(void* p) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_live) return;
    size_t i = slot_of(p);
    for (size_t k = 0; k < kSlots; ++k, i = (i + 1) & (kSlots - 1)) {
        if (!g_tab[i].ptr) return;
        if (g_tab[i].ptr == p) {
            g_tab[i].ptr = (void*)1; // tombstone
            g_live_bytes -= g_tab[i].weight;
            g_tab[i].weight = 0;
            --g_live;
            return;
        }
    }
}

inline void* do_new(size_t n) {
    void* p = std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    if (g_on.load(std::memory_order_relaxed) == 1 && !t_in) record(p, n);
    return p;
}
inline void do_delete(void* p) {
    if (!p) return;
    if (g_on.load(std::memory_order_relaxed) == 1 && !t_in) forget(p);
    std::free(p);
}

} // namespace

void* operator new(size_t n) { return do_new(n); }
void* operator new[](size_t n) { return do_new(n); }
void* operator new(size_t n, const std::nothrow_t&) noexcept {
    try { return do_new(n); } catch (...) { return nullptr; }
}
void* operator new[](size_t n, const std::nothrow_t&) noexcept {
    try { return do_new(n); } catch (...) { return nullptr; }
}
void operator delete(void* p) noexcept { do_delete(p); }
void operator delete[](void* p) noexcept { do_delete(p); }
void operator delete(void* p, size_t) noexcept { do_delete(p); }
void operator delete[](void* p, size_t) noexcept { do_delete(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { do_delete(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { do_delete(p); }

// Prints the stacks holding the most sampled live bytes. Frames are given as
// library+offset, for llvm-symbolizer on the unstripped library.
// Starts sampling when NWII_HEAPSAMPLE=1 (called once the files/env
// switches are loaded; allocations made before are not seen).
extern "C" void HeapSampleEnable() {
    const char* e = std::getenv("NWII_HEAPSAMPLE");
    if (!e || e[0] != '1' || g_tab) return;
    g_tab = (Rec*)std::calloc(kSlots, sizeof(Rec));
    if (g_tab) g_on = 1;
}

extern "C" void HeapSampleDump() {
    if (g_on != 1) return;
    struct Agg {
        uintptr_t pcs[kDepth];
        size_t bytes;
        size_t count;
    };
    constexpr size_t kAgg = 512;
    static Agg* agg = (Agg*)std::calloc(kAgg, sizeof(Agg));
    if (!agg) return;
    std::memset(agg, 0, kAgg * sizeof(Agg));
    size_t nagg = 0, total = 0;
    t_in = true;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (size_t i = 0; i < kSlots; ++i) {
            const Rec& r = g_tab[i];
            if (!r.ptr || r.ptr == (void*)1) continue;
            total += r.weight;
            size_t k = 0;
            for (; k < nagg; ++k)
                if (std::memcmp(agg[k].pcs, r.pcs, sizeof(r.pcs)) == 0) break;
            if (k == nagg) {
                if (nagg == kAgg) continue;
                std::memcpy(agg[k].pcs, r.pcs, sizeof(r.pcs));
                ++nagg;
            }
            agg[k].bytes += r.weight;
            ++agg[k].count;
        }
    }
    std::printf("[HEAP] sampled live %zu MB in %zu stacks\n", total >> 20, nagg);
    for (int shown = 0; shown < 12; ++shown) {
        size_t best = nagg;
        for (size_t k = 0; k < nagg; ++k)
            if (agg[k].bytes && (best == nagg || agg[k].bytes > agg[best].bytes)) best = k;
        if (best == nagg || agg[best].bytes < (1u << 20)) break;
        std::printf("[HEAP] %zu MB (%zu):", agg[best].bytes >> 20, agg[best].count);
        for (int d = 0; d < kDepth && agg[best].pcs[d]; ++d) {
            Dl_info di{};
            if (dladdr((void*)agg[best].pcs[d], &di) && di.dli_fname) {
                const char* base = std::strrchr(di.dli_fname, '/');
                std::printf(" %s+0x%lx", base ? base + 1 : di.dli_fname,
                            (unsigned long)(agg[best].pcs[d] - (uintptr_t)di.dli_fbase));
            } else {
                std::printf(" 0x%lx", (unsigned long)agg[best].pcs[d]);
            }
        }
        std::printf("\n");
        agg[best].bytes = 0;
    }
    std::fflush(stdout);
    t_in = false;
}
#else
extern "C" void HeapSampleEnable() {}
extern "C" void HeapSampleDump() {}
#endif
