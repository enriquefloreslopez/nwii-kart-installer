#include "runtime/env.h"
#include "runtime/hw/hw.h"
#include "runtime/config.h"
#include "runtime/cpu_context.h"
#include <iostream>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>
#include <thread>
#include <condition_variable>

namespace nwii::runtime {
    extern MMU* g_mmu;
    extern CPUContext *g_ctx_ptr;
    extern uint64_t get_os_time(); 
}

#include "runtime/event_scheduler.h"

namespace nwii::runtime::hw {

bool ax_run_command_list(uint32_t addr, uint32_t words);

// The AX microcode runs on its own thread, as the DSP runs beside the CPU on
// the console: the game thread only hands over the command list, and the
// "frame done" reply (sent 1 ms later, as before) waits for it only if the
// mixing has not finished by then. About 4% of the game thread in races.
// NWII_DSPSYNC=1: mix on the game thread when the list arrives.
namespace {
std::mutex s_dsp_job_mu;
std::condition_variable s_dsp_job_cv;
uint32_t s_dsp_job_addr = 0, s_dsp_job_words = 0;
bool s_dsp_job_pending = false, s_dsp_job_running = false;
std::thread s_dsp_thread;

void dsp_job_wait() {
    std::unique_lock<std::mutex> lk(s_dsp_job_mu);
    s_dsp_job_cv.wait(lk, [] { return !s_dsp_job_pending && !s_dsp_job_running; });
}

void dsp_job_start(uint32_t addr, uint32_t words) {
    static const bool sync = NWII_GETENV("NWII_DSPSYNC") != nullptr;
    if (sync) {
        ax_run_command_list(addr, words);
        return;
    }
    static bool started = false;
    if (!started) {
        started = true;
        s_dsp_thread = std::thread([] {
            std::unique_lock<std::mutex> lk(s_dsp_job_mu);
            for (;;) {
                s_dsp_job_cv.wait(lk, [] { return s_dsp_job_pending; });
                s_dsp_job_pending = false;
                s_dsp_job_running = true;
                const uint32_t a = s_dsp_job_addr, w = s_dsp_job_words;
                lk.unlock();
                ax_run_command_list(a, w);
                lk.lock();
                s_dsp_job_running = false;
                s_dsp_job_cv.notify_all();
            }
        });
        s_dsp_thread.detach();
    }
    dsp_job_wait();
    {
        std::lock_guard<std::mutex> lk(s_dsp_job_mu);
        s_dsp_job_addr = addr;
        s_dsp_job_words = words;
        s_dsp_job_pending = true;
    }
    s_dsp_job_cv.notify_all();
}
} // namespace

static uint16_t dsp_mbox_cpu_hi = 0;
static uint16_t dsp_mbox_cpu_lo = 0;
static uint16_t dsp_mbox_dsp_hi = 0;
static uint16_t dsp_mbox_dsp_lo = 0;
static uint32_t ar_mmaddr = 0;
static uint32_t ar_araddr = 0;
static uint32_t ar_cnt = 0;
// DSPCSR bit layout (Dolphin UDSPControl): RES=0x0001, PIINT=0x0002,



static constexpr uint16_t CSR_INT_BITS = 0x00A8; 
static uint16_t dsp_control = 0x0800; 
static uint16_t ar_size = 0;    
static uint16_t ar_mode = 0;    
static uint16_t ar_refresh = 0; 



static void dsp_update_pi();



static void ar_dma_execute() {
    bool dir = (ar_cnt & 0x80000000) != 0;
    uint32_t count = ar_cnt & 0x7FFFFFFF;
    uint32_t mm = ar_mmaddr & 0x01FFFFFF;
    uint32_t ar_a = ar_araddr & 0x00FFFFFF;
    if (g_mmu && count > 0) {
        uint8_t *mem1 = nwii::runtime::g_mmu->mem1.data();
        uint8_t *mem2 = nwii::runtime::g_mmu->mem2.data();
        uint32_t mem1_size = nwii::runtime::g_mmu->mem1.size();
        uint32_t mem2_size = nwii::runtime::g_mmu->mem2.size();
        if (mm < mem1_size && ar_a < mem2_size) {
            uint32_t copy_count = std::min({count, mem1_size - mm, mem2_size - ar_a});
            if (!dir) std::memcpy(mem2 + ar_a, mem1 + mm, copy_count);
            else std::memcpy(mem1 + mm, mem2 + ar_a, copy_count);
        }
    }

    

    
    
    EventScheduler::get().schedule_after(
        (uint64_t)count / 2 + 64, [](CPUContext&, uint64_t) {
            ar_cnt = 0;
            dsp_control |= 0x0020;
            dsp_update_pi();
        });
}





static uint32_t adma_addr = 0;      
static uint16_t adma_control = 0;   
static uint64_t s_adma_event_id = 0;
static std::mutex adma_mutex;
static std::vector<int16_t> adma_ring; 


static std::atomic<uint64_t> s_audio_frames_in{0};
static std::atomic<uint64_t> s_adma_events{0}, s_adma_starts{0}, s_adma_stops{0};
static std::atomic<uint64_t> s_adma_late{0}, s_adma_dropped{0}, s_adma_catchup{0};
// DMA periods the game still owes (see adma_event_cb), and whether the
// catch-up capture is scheduled.
static uint8_t s_adma_owed = 0;
static uint64_t s_adma_catchup_id = 0;
static uint32_t s_adma_last_blocks = 0;

// Frames per second produced by the AI DMA over the last call interval
// (called every 5 s by the stats line).
uint64_t dsp_audio_rate() {
    static uint64_t last = 0;
    const uint64_t now = s_audio_frames_in.load();
    const uint64_t rate = (now - last) / 5;
    last = now;
    static uint64_t le = 0, ls = 0, lt = 0, ll = 0, ld = 0, lc = 0;
    std::cout << "[ADMA] events/s=" << (s_adma_events - le) / 5 << " starts/s="
              << (s_adma_starts - ls) / 5 << " stops/s=" << (s_adma_stops - lt) / 5
              << " late/s=" << (s_adma_late - ll) / 5
              << " dropped/s=" << (s_adma_dropped - ld) / 5
              << " catchup/s=" << (s_adma_catchup - lc) / 5
              << " blocks=" << s_adma_last_blocks << std::endl;
    le = s_adma_events; ls = s_adma_starts; lt = s_adma_stops; ll = s_adma_late;
    ld = s_adma_dropped; lc = s_adma_catchup;
    return rate;
}

size_t dsp_audio_pull(int16_t* out, size_t frames) {
    std::lock_guard<std::mutex> lock(adma_mutex);
    size_t have = adma_ring.size() / 2;
    size_t n = have < frames ? have : frames;
    std::memcpy(out, adma_ring.data(), n * 2 * sizeof(int16_t));
    adma_ring.erase(adma_ring.begin(), adma_ring.begin() + n * 2);
    if (n < frames)
        std::memset(out + n * 2, 0, (frames - n) * 2 * sizeof(int16_t));
    return n;
}

// Catch-up captures that would read a frame already captured (AX double-
// buffers; the DSP had not re-mixed it yet) are retried 0.5 ms later, up to
// 4 times. NWII_ADMA_NODEDUP=1 disables. Written with Nemotron Ultra.
// --- FNV-1a 64-bit hash helper --------------------------------------------
static uint64_t fnv1a_64(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

// --- Dedup state -----------------------------------------------------------
static uint64_t s_last_hash[2] = {0, 0};   // most recent, previous
static bool     s_last_hash_valid[2] = {false, false};
static uint8_t  s_catchup_retry = 0;       // retries for current catch-up

// --- adma_capture ----------------------------------------------------------
// If catchup=true, this is a catch-up attempt; returns true if frame was pushed.
static bool adma_capture(bool catchup) {
    static const bool s_nowait = NWII_GETENV("NWII_ADMA_NOWAIT") != nullptr;
    static const bool s_nodedup = NWII_GETENV("NWII_ADMA_NODEDUP") != nullptr;
    if (!s_nowait) dsp_job_wait();

    uint32_t blocks = adma_control & 0x7FFF;
    uint32_t bytes  = blocks * 32;
    if (!(g_mmu && bytes > 0)) return false;

    // Read buffer into temp to hash before locking ring
    std::vector<int16_t> tmp;
    tmp.reserve(bytes / 2);
    uint32_t va = adma_addr | 0x80000000;
    for (uint32_t i = 0; i + 3 < bytes; i += 4) {
        tmp.push_back((int16_t)g_mmu->read16(va + i + 2));
        tmp.push_back((int16_t)g_mmu->read16(va + i));
    }

    // Hash & dedup logic
    uint64_t h = fnv1a_64(tmp.data(), tmp.size() * sizeof(int16_t));
    bool all_zero = true;
    for (int16_t v : tmp) if (v != 0) { all_zero = false; break; }

    if (catchup && !s_nodedup) {
        // Catch-up: skip if matches last or prev (unless all-zero)
        if (!all_zero && ((s_last_hash_valid[0] && h == s_last_hash[0]) ||
                          (s_last_hash_valid[1] && h == s_last_hash[1]))) {
            return false; // duplicate, caller will reschedule
        }
    } else if (!catchup && !s_nodedup) {
        // Regular: skip only if matches BOTH last AND prev (persistent silence)
        if (!all_zero && s_last_hash_valid[0] && s_last_hash_valid[1] &&
            h == s_last_hash[0] && h == s_last_hash[1]) {
            // Not pushed, but the period still ends: AIDINT as on hardware.
            dsp_control |= 0x0008;
            dsp_update_pi();
            return false;
        }
    }

    // Push to ring
    {
        std::lock_guard<std::mutex> lock(adma_mutex);
        if (adma_ring.size() + tmp.size() <= 32000 * 2) {
            adma_ring.insert(adma_ring.end(), tmp.begin(), tmp.end());
            s_audio_frames_in += tmp.size() / 2;
        }
    }

    // Update history
    s_last_hash[1] = s_last_hash[0];
    s_last_hash_valid[1] = s_last_hash_valid[0];
    s_last_hash[0] = h;
    s_last_hash_valid[0] = true;

    if (catchup) s_catchup_retry = 0; // reset on success

    dsp_control |= 0x0008;
    dsp_update_pi();
    return true;
}

// --- adma_event_cb ---------------------------------------------------------
static void adma_event_cb(CPUContext&, uint64_t) {
    ++s_adma_events;
    if (!(adma_control & 0x8000)) return;

    static const bool s_repeat = NWII_GETENV("NWII_ADMA_REPEAT") != nullptr;
    if (!s_repeat && (dsp_control & 0x0008)) {
        ++s_adma_late;
        if (s_adma_owed < 8) ++s_adma_owed;
        else ++s_adma_dropped;
        return;
    }
    adma_capture(false); // regular capture
}

// --- adma_catchup_cb -------------------------------------------------------
static void adma_catchup_cb(CPUContext&, uint64_t) {
    s_adma_catchup_id = 0;
    if (!(adma_control & 0x8000) || (dsp_control & 0x0008) || s_adma_owed == 0)
        return;

    if (dsp_control & 0x0080) { // DSP still busy
        s_adma_catchup_id = EventScheduler::get().schedule_after(
            g_ctx_ptr->tb_freq / 2000, adma_catchup_cb);
        return;
    }

    // Try capture; if duplicate, reschedule up to 4 times (0.5 ms each)
    if (adma_capture(true)) {
        --s_adma_owed;
        ++s_adma_catchup;
    } else if (s_catchup_retry < 4) {
        ++s_catchup_retry;
        s_adma_catchup_id = EventScheduler::get().schedule_after(
            g_ctx_ptr->tb_freq / 2000, adma_catchup_cb);
    } else {
        // Max retries reached: capture anyway to unblock
        s_catchup_retry = 0;
        adma_capture(false); // capture anyway as a regular period
        --s_adma_owed;
        ++s_adma_catchup;
    }
}

// three DSP subsystem sources — Dolphin's (csr >> 1) & csr trick.
static void dsp_update_pi() {
    if ((dsp_control >> 1) & dsp_control & CSR_INT_BITS)
        trigger_pi_interrupt(0x40);
    else
        clear_pi_interrupt(0x40);
}





int dsp_pending_os_interrupt() {
    uint16_t pending = (dsp_control >> 1) & dsp_control & CSR_INT_BITS;
    if (pending & 0x0080) return 7; 
    if (pending & 0x0020) return 6; 
    if (pending & 0x0008) return 5; 
    return 7;
}



void register_dsp(MMIODispatcher& dispatcher) {{
    dispatcher.register_region(0xCC005000, 0xCC0050FF,
        [](uint32_t addr) -> uint32_t {
            if (addr == 0xCC005000 || addr == 0xCC005002) return dsp_mbox_cpu_hi;
            if (addr == 0xCC005004) return dsp_mbox_dsp_hi;
            if (addr == 0xCC005006) {
                uint16_t val = dsp_mbox_dsp_lo;
                dsp_mbox_dsp_hi &= ~0x8000;

                
                
                dsp_control &= ~0x0080;
                dsp_update_pi();
                if (NWII_GETENV("NWII_DSPTRACE"))
                    std::cout << "[DSPm] mail read lo=0x" << std::hex << val
                              << " (hi was 0x" << (dsp_mbox_dsp_hi | 0x8000)
                              << ") csr=0x" << dsp_control << std::dec << "\n";
                return val;
            }
            if (addr == 0xCC005008 || addr == 0xCC00500A) return dsp_control;
            if (addr == 0xCC005012) return ar_size;

            
            if (addr == 0xCC005016) return ar_mode | 0x0001;
            if (addr == 0xCC00501A) return ar_refresh;
            if (addr == 0xCC005020) return ar_mmaddr;
            if (addr == 0xCC005024) return ar_araddr;
            if (addr == 0xCC005028) return ar_cnt;
            if (addr == 0xCC005030) return adma_addr >> 16;
            if (addr == 0xCC005032) return adma_addr & 0xFFFF;
            if (addr == 0xCC005036) return adma_control;
            if (addr == 0xCC00503A) {

                if (!(adma_control & 0x8000)) return 0;
                return 0; 
            }
            return 0;
        },
        [](uint32_t addr, uint32_t val) {
            static const bool artrace = NWII_GETENV("NWII_ARTRACE") != nullptr;
            if (artrace && (addr & 0xFFF0) >= 0x5010 && (addr & 0xFFF0) < 0x5030)
                std::cout << "[ARw] 0x" << std::hex << (addr & 0xFFFF)
                          << " = 0x" << val << std::dec << "\n";
            if (addr == 0xCC005000 || addr == 0xCC005002) {
                
                // and speak the AX ucode protocol (Dolphin AXUCode::HandleMail):

                

                

                
                
                static uint16_t s_cpu_mail_hi = 0;
                static int s_ax_state = 0; 
                static uint32_t s_cmdlist_words = 0;
                bool completed = (addr == 0xCC005002);
                if (addr == 0xCC005000)
                    s_cpu_mail_hi = val & 0xFFFF;
                dsp_mbox_cpu_hi = (val & 0x7FFF) | 0x8000;
                dsp_mbox_cpu_hi &= ~0x8000;
                if (completed && (dsp_control & 0x0100)) {
                    uint32_t mail = ((uint32_t)s_cpu_mail_hi << 16) | (val & 0xFFFF);
                    auto reply = [](uint16_t lo) {
                        EventScheduler::get().schedule_after(
                            g_ctx_ptr->tb_freq / 1000, [lo](CPUContext&, uint64_t) {
                                dsp_mbox_dsp_hi = 0xDCD1;
                                dsp_mbox_dsp_lo = lo;
                                dsp_control |= 0x0080;
                                dsp_update_pi();
                            });
                    };
                    if (s_ax_state == 1) {
                        // Command list address: run the AX microcode natively,
                        // then report the frame done (DSP_YIELD).
                        dsp_job_start(mail, s_cmdlist_words);
                        EventScheduler::get().schedule_after(
                            g_ctx_ptr->tb_freq / 1000, [](CPUContext&, uint64_t) {
                                dsp_job_wait();
                                dsp_mbox_dsp_hi = 0xDCD1;
                                dsp_mbox_dsp_lo = 0x0002;
                                dsp_control |= 0x0080;
                                dsp_update_pi();
                            });
                        s_ax_state = 2;
                    } else if ((mail & 0xFFFF0000u) == 0xBABE0000u) {
                        s_ax_state = 1;
                        s_cmdlist_words = mail & 0xFFFF;
                    } else if (mail == 0xCDD10001u) {
                        reply(0x0001); 
                        s_ax_state = 0;
                    } else if ((mail & 0xFFFF0000u) == 0xCDD10000u) {
                        s_ax_state = 0; 
                        reply(0x0000);
                    } else {

                        reply(0x0000);
                    }
                }
                if (NWII_GETENV("NWII_DSPTRACE"))
                    std::cout << "[DSPm] cpu mail write @" << std::hex
                              << (addr & 0xFFFF) << " val=0x" << val
                              << " csr=0x" << dsp_control << std::dec << "\n";
            } else if (addr == 0xCC005004 || addr == 0xCC005006) {
                if (val & 0x8000) dsp_mbox_dsp_hi &= ~0x8000;
            } else if (addr == 0xCC005008 || addr == 0xCC00500A) {
                uint16_t val16 = val & 0xFFFF;
                if (NWII_GETENV("NWII_DSPTRACE"))
                    std::cout << "[DSPm] csr write val=0x" << std::hex
                              << (val & 0xFFFF) << " csr=0x" << dsp_control
                              << std::dec << "\n";

                
                // AIDINT acknowledged while DMA periods are owed: capture
                // the frame the handler is about to queue a little later.
                const bool aid_ack = (dsp_control & 0x0008) && (val16 & 0x0008);
                uint16_t kept_ints = dsp_control & CSR_INT_BITS & ~val16;
                bool was_halted = (dsp_control & 0x0800) != 0;
                bool is_halted = (val16 & 0x0800) != 0;
                dsp_control = kept_ints | (val16 & ~(CSR_INT_BITS | 0x0001));

                

                
                
                if ((val16 & 0x0001) || (was_halted && !is_halted)) {
                    dsp_mbox_dsp_hi = 0xDCD1;
                    dsp_mbox_dsp_lo = 0x0000;
                }
                dsp_update_pi();
                // 1.5 ms: AX only queues a new mix once the DSP has replied
                // "frame done" (1 ms after the command list); earlier, the
                // DMA was pointed at a buffer not mixed again (the frame
                // from two periods before).
                if (aid_ack && s_adma_owed > 0 && s_adma_catchup_id == 0)
                    s_adma_catchup_id = EventScheduler::get().schedule_after(
                        g_ctx_ptr->tb_freq * 3 / 2000, adma_catchup_cb);
            } else if (addr == 0xCC005012) {
                ar_size = val & 0xFFFF;
            } else if (addr == 0xCC005016) {
                ar_mode = val & 0xFFFF;
            } else if (addr == 0xCC00501A) {
                ar_refresh = val & 0xFFFF;
            } else if (addr == 0xCC005030) {
                adma_addr = (adma_addr & 0x0000FFFF) | ((val & 0xFFFF) << 16);
            } else if (addr == 0xCC005032) {
                adma_addr = (adma_addr & 0xFFFF0000) | (val & 0xFFFF);
            } else if (addr == 0xCC005036) {
                bool was_on = (adma_control & 0x8000) != 0;
                adma_control = val & 0xFFFF;
                s_adma_last_blocks = adma_control & 0x7FFF;
                if (!was_on && (adma_control & 0x8000)) ++s_adma_starts;
                if (was_on && !(adma_control & 0x8000)) ++s_adma_stops;
                if (!was_on && (adma_control & 0x8000)) {
                    if (s_adma_event_id != 0) {
                        EventScheduler::get().cancel(s_adma_event_id);
                    }
                    // One block plays in (bytes / 4) samples at 32 kHz: AX
                    // queues 96-sample (3 ms) frames, so the DMA interrupt has
                    // to follow the real length or audio runs slow.
                    const uint64_t frames = std::max<uint64_t>(1, uint64_t(adma_control & 0x7FFF) * 32 / 4);
                    s_adma_event_id = EventScheduler::get().schedule_recurring(
                        g_ctx_ptr->tb_freq * frames / 32000, adma_event_cb);
                } else if (was_on && !(adma_control & 0x8000)) {
                    if (s_adma_event_id != 0) {
                        EventScheduler::get().cancel(s_adma_event_id);
                        s_adma_event_id = 0;
                    }
                    if (s_adma_catchup_id != 0) {
                        EventScheduler::get().cancel(s_adma_catchup_id);
                        s_adma_catchup_id = 0;
                    }
                    s_adma_owed = 0;
                }
            } else if (addr == 0xCC005020) {
                ar_mmaddr = val;
            } else if (addr == 0xCC005024) {
                ar_araddr = val;
            } else if (addr == 0xCC005028) {
                ar_cnt = val;
                ar_dma_execute();
            }
        },
        
        // (Dolphin DSP.cpp: MMADDR_H/L, ARADDR_H/L, CNT_H/L) and the SDK's

        

        
        [](uint32_t addr) -> uint16_t {
            if (addr == 0xCC005020) return (uint16_t)(ar_mmaddr >> 16);
            if (addr == 0xCC005022) return (uint16_t)ar_mmaddr;
            if (addr == 0xCC005024) return (uint16_t)(ar_araddr >> 16);
            if (addr == 0xCC005026) return (uint16_t)ar_araddr;
            if (addr == 0xCC005028) return (uint16_t)(ar_cnt >> 16);
            if (addr == 0xCC00502A) return (uint16_t)ar_cnt;
            return (uint16_t)MMIODispatcher::get().read32(addr);
        },
        [](uint32_t addr, uint16_t val) {
            static const bool artrace = NWII_GETENV("NWII_ARTRACE") != nullptr;
            if (artrace && (addr & 0xFFFF) >= 0x5020 && (addr & 0xFFFF) < 0x5030)
                std::cout << "[ARw16] 0x" << std::hex << (addr & 0xFFFF)
                          << " = 0x" << val << std::dec << "\n";
            if      (addr == 0xCC005020) ar_mmaddr = (ar_mmaddr & 0x0000FFFF) | ((uint32_t)val << 16);
            else if (addr == 0xCC005022) ar_mmaddr = (ar_mmaddr & 0xFFFF0000) | val;
            else if (addr == 0xCC005024) ar_araddr = (ar_araddr & 0x0000FFFF) | ((uint32_t)val << 16);
            else if (addr == 0xCC005026) ar_araddr = (ar_araddr & 0xFFFF0000) | val;
            else if (addr == 0xCC005028) ar_cnt = (ar_cnt & 0x0000FFFF) | ((uint32_t)val << 16);
            else if (addr == 0xCC00502A) {
                ar_cnt = (ar_cnt & 0xFFFF0000) | val;
                ar_dma_execute();
            }
            else MMIODispatcher::get().write32(addr, val);
        }
    );
}}

void dsp_trigger_interrupt() {
    if (dsp_control & 0x0100) {
        dsp_control |= 0x0080;
        trigger_pi_interrupt(0x40);
    }
}

} 
