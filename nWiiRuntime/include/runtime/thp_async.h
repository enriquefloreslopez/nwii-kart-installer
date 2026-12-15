// Asynchronous THP frame decode (native_thp.cpp).
#pragma once

#include <atomic>
#include <cstdint>

namespace nwii::thp {

extern std::atomic<int> g_thp_pending;

void WaitPendingImpl(uint32_t paddr, uint32_t bytes);

// Returns at once if g_thp_pending == 0 (relaxed atomic load: ~free, called for texture lookups),
// otherwise blocks until no pending job overlaps [paddr, paddr+bytes).
inline void WaitPending(uint32_t paddr, uint32_t bytes) {
    if (g_thp_pending.load(std::memory_order_relaxed) != 0) {
        WaitPendingImpl(paddr, bytes);
    }
}

void WaitAll();

} // namespace nwii::thp
