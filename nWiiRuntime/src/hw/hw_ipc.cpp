#include "runtime/env.h"
#include "runtime/hw/hw.h"
#include "runtime/config.h"
#include "runtime/cpu_context.h"
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <algorithm>

namespace nwii::runtime {
    extern CPUContext* g_ctx_ptr;
    extern MMU* g_mmu;
    extern int g_ipc_interrupt_delay;
}

namespace nwii::runtime::hw {

static uint32_t ipc_arm_msg = 0;
static uint32_t ipc_arm_ctrl = 0;
static uint32_t ipc_ppc_ctrl = 0;
uint32_t ipc_ppc_msg = 0;

extern "C" int32_t handle_ios_ipc(nwii::runtime::CPUContext& ctx, uint32_t request_addr);

int32_t dispatch_ipc(CPUContext& ctx, uint32_t virt_addr) {
  int32_t result = handle_ios_ipc(ctx, virt_addr);

  ipc_arm_msg  = virt_addr & 0x1FFFFFFF;
  ipc_arm_ctrl = 0x00000003; 
  
  return result;
}

int32_t ipc_dispatch_request(CPUContext &ctx, uint32_t req_addr) {
  uint32_t virt_addr = req_addr;
  if ((virt_addr & 0xF0000000) == 0xC0000000) virt_addr = (virt_addr & 0x0FFFFFFF) | 0x80000000;
  if ((virt_addr & 0xF0000000) == 0xD0000000) virt_addr = (virt_addr & 0x0FFFFFFF) | 0x90000000;

  return dispatch_ipc(ctx, virt_addr);
}

void hle_set_ipc_arm_msg(uint32_t req_addr) {
  ipc_arm_msg = req_addr & 0x1FFFFFFF;
  ipc_arm_ctrl = 0x00000002;
  ipc_ppc_ctrl |= 0x00000004;
  g_ipc_interrupt_delay = 5000;
}



// IOS answers in place: the command word becomes IPC_REPLY (8) and the word
// that held the fd receives the original command. The PPC reply handler reads
// that word to decide which buffers to invalidate; leaving the fd there made a
// reply to fd 7 look like an ioctlv and walk garbage vectors forever.
void ipc_write_reply_header(uint32_t req_addr) {
  constexpr uint32_t ipc_reply = 8;
  const uint32_t command = g_mmu->read32(req_addr);
  if (command == ipc_reply) return;
  g_mmu->write32(req_addr + 8, command);
  g_mmu->write32(req_addr, ipc_reply);
}

void ipc_post_reply(uint32_t req_addr) {
  ipc_write_reply_header(req_addr);
  ipc_arm_msg = req_addr & 0x1FFFFFFF;
  ipc_ppc_ctrl &= ~0x01;
  ipc_ppc_ctrl |= 0x26; 
  g_ipc_interrupt_delay = 50;
}

void register_ipc(MMIODispatcher& dispatcher) {{
    dispatcher.register_region(0xCD000000, 0xCD00FFFF, 
        [](uint32_t addr) -> uint32_t {
            switch (addr & 0x00FFFFFF) {
            case 0x000000: return ipc_ppc_msg;
            case 0x000004: return ipc_ppc_ctrl;
            case 0x000008: return ipc_arm_msg;
            case 0x00000C: return ipc_arm_ctrl;
            default: return 0;
            }
        },
        [](uint32_t addr, uint32_t val) {
            switch (addr & 0x00FFFFFF) {
            case 0x000000: {
                ipc_ppc_msg = val;
                break;
            }
            case 0x000004: {
                constexpr uint32_t execute = 0x01;
                constexpr uint32_t acknowledge = 0x02;
                constexpr uint32_t reply = 0x04;
                constexpr uint32_t reload = 0x08;
                constexpr uint32_t interrupt_enable = 0x30;

                // Clear old notifications before publishing new ones for X1.
                ipc_ppc_ctrl &= ~(val & (acknowledge | reply | reload));
                ipc_ppc_ctrl = (ipc_ppc_ctrl & ~interrupt_enable) |
                               (val & interrupt_enable);
                if (val & execute) {
                    ipc_ppc_ctrl |= execute;
                    int32_t result = g_ctx_ptr
                        ? ipc_dispatch_request(*g_ctx_ptr, ipc_ppc_msg)
                        : 0;
                    std::cout << "[IPC] Request sent from PPC! result=" << result << "\n";
                    ipc_ppc_ctrl &= ~execute;
                    ipc_ppc_ctrl |= acknowledge;
                    // A request that remains pending still needs a transport ACK.
                    if (result != -0x70000001)
                        ipc_ppc_ctrl |= reply;
                    g_ipc_interrupt_delay = 50;
                }
                break;
            }

            case 0x00000C: {
                ipc_arm_ctrl &= ~(val & 0x03);
                if (!(ipc_arm_ctrl & 3)) {
                    if (NWII_GETENV("NWII_SAMPLE") && (pi_intsr & 0x4000)) {
                        static int n = 0;
                        if (n++ < 6)
                            std::cout << "[IPC] armctrl write 0x" << std::hex
                                      << val << " swallows pending irq\n" << std::dec;
                    }
                    clear_pi_interrupt(0x00004000);
                }
                break;
            }
            } 
        }
    );
    dispatcher.register_region(0x0D000000, 0x0D00FFFF, 
        [&dispatcher](uint32_t a) { return dispatcher.read32(a | 0xC0000000); },
        [&dispatcher](uint32_t a, uint32_t v) { dispatcher.write32(a | 0xC0000000, v); }
    );
}}

} 
