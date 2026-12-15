#include "runtime/hw/hw.h"
#include "runtime/cpu_context.h"

namespace nwii::runtime::hw {

static constexpr uint32_t playback = 0x01;
static constexpr uint32_t stream_48khz = 0x02;
static constexpr uint32_t interrupt_enable = 0x04;
static constexpr uint32_t interrupt_pending = 0x08;
static constexpr uint32_t interrupt_hold = 0x10;
static constexpr uint32_t counter_reset = 0x20;
static constexpr uint32_t dma_32khz = 0x40;
static constexpr uint32_t interrupt_line = 0x20;

static uint32_t ai_cr = 0;
static uint32_t ai_vr = 0;
static uint32_t ai_scnt = 0;
static uint32_t ai_it = 0;
static uint32_t ai_last_sample = 0;
static uint64_t ai_start_time = 0;

static uint32_t sample_count(uint64_t now) {
    if (!(ai_cr & playback)) return ai_scnt;
    const uint64_t samples_per_ms = (ai_cr & stream_48khz) ? 48 : 32;
    return ai_scnt + static_cast<uint32_t>((now - ai_start_time) * samples_per_ms / 1000);
}

static void update_interrupt_line() {
    if ((ai_cr & (interrupt_pending | interrupt_enable)) ==
        (interrupt_pending | interrupt_enable))
        trigger_pi_interrupt(interrupt_line);
    else
        clear_pi_interrupt(interrupt_line);
}

void ai_update() {
    const auto current = sample_count(nwii::runtime::get_os_time());
    const auto elapsed = current - ai_last_sample;
    const auto until_interrupt = ai_it - ai_last_sample;
    ai_last_sample = current;
    if ((ai_cr & playback) && !(ai_cr & interrupt_hold) &&
        until_interrupt != 0 && until_interrupt <= elapsed) {
        ai_cr |= interrupt_pending;
        update_interrupt_line();
    }
}

void register_ai(MMIODispatcher& dispatcher) {
    dispatcher.register_region(0xCC006C00, 0xCC006CFF,
        [](uint32_t addr) -> uint32_t {
            ai_update();
            switch (addr) {
            case 0xCC006C00: return ai_cr;
            case 0xCC006C04: return ai_vr;
            case 0xCC006C08: return sample_count(nwii::runtime::get_os_time());
            case 0xCC006C0C: return ai_it;
            default: return 0;
            }
        },
        [](uint32_t addr, uint32_t val) {
            const auto now = nwii::runtime::get_os_time();
            switch (addr) {
            case 0xCC006C00: {
                ai_update();
                if ((val & counter_reset) || ((val ^ ai_cr) & (playback | stream_48khz))) {
                    ai_scnt = (val & counter_reset) ? 0 : sample_count(now);
                    ai_start_time = now;
                    ai_last_sample = ai_scnt;
                }
                const uint32_t pending = (ai_cr & interrupt_pending) & ~val;
                ai_cr = pending | (val & (playback | stream_48khz | interrupt_enable | interrupt_hold | dma_32khz));
                update_interrupt_line();
                break;
            }
            case 0xCC006C04:
                ai_vr = val;
                break;
            case 0xCC006C08:
                ai_scnt = val;
                ai_last_sample = val;
                ai_start_time = now;
                break;
            case 0xCC006C0C:
                ai_scnt = sample_count(now);
                ai_start_time = now;
                ai_it = val;
                break;
            }
        });

    // Wii software also accesses AI through the 0x0D bus.
    for (uint32_t base : {0x0D006C00u, 0xCD006C00u}) {
        dispatcher.register_region(base, base + 0x0F,
            [&dispatcher](uint32_t addr) {
                return dispatcher.read32(0xCC000000u | (addr & 0x00FFFFFFu));
            },
            [&dispatcher](uint32_t addr, uint32_t val) {
                dispatcher.write32(0xCC000000u | (addr & 0x00FFFFFFu), val);
            });
    }
}

} // namespace nwii::runtime::hw
