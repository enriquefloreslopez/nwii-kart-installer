#include "runtime/cpu_context.h"
#include "input/input_manager.h"
#include <bit>

using namespace nwii::runtime;
using namespace nwii::runtime::input;

extern "C" {

void PADInit(CPUContext& ctx) {}
void WPADInit(CPUContext& ctx) {}
void KPADInit(CPUContext& ctx) {}

void WPADProbe(CPUContext& ctx) {
    const auto state = InputManager::get().get_wiimote_state(static_cast<int32_t>(ctx.gpr[3]));
    if (ctx.gpr[4])
        ctx.mmu.write32(ctx.gpr[4], state.err == 0 ? 0 : 0xff);
    ctx.gpr[3] = state.err;
}

void PADRead(CPUContext& ctx) {
    uint32_t pad_status_array_addr = ctx.gpr[3];
    for (int i = 0; i < 4; ++i) {
        const uint32_t offset = pad_status_array_addr + i * 12;
        GameCubePadState state = InputManager::get().get_gcpad_state(i);

        ctx.mmu.write16(offset, state.buttons);
        ctx.mmu.write8(offset + 2, (uint8_t)state.stick_x);
        ctx.mmu.write8(offset + 3, (uint8_t)state.stick_y);
        ctx.mmu.write8(offset + 4, (uint8_t)state.substick_x);
        ctx.mmu.write8(offset + 5, (uint8_t)state.substick_y);
        ctx.mmu.write8(offset + 6, state.trigger_l);
        ctx.mmu.write8(offset + 7, state.trigger_r);
        ctx.mmu.write8(offset + 8, state.buttons & 0x0100 ? 0xFF : 0);
        ctx.mmu.write8(offset + 9, state.buttons & 0x0200 ? 0xFF : 0);
        ctx.mmu.write8(offset + 10, state.err);
        ctx.mmu.write8(offset + 11, 0);
    }
    ctx.gpr[3] = 0;
}

void WPADRead(CPUContext& ctx) {
    int32_t chan = (int32_t)ctx.gpr[3];
    uint32_t data_ptr = ctx.gpr[4];

    if (chan >= 0 && chan < 4 && data_ptr != 0) {
        WiimoteState state = InputManager::get().get_wiimote_state(chan);
        ctx.mmu.write32(data_ptr + 0x00, state.err);
        ctx.mmu.write32(data_ptr + 0x04, state.buttons);
    }
    ctx.gpr[3] = 0; 
}

void KPADRead(CPUContext& ctx) {
    int32_t chan = (int32_t)ctx.gpr[3];
    uint32_t data_array_ptr = ctx.gpr[4];
    uint32_t length = ctx.gpr[5];

    int read_count = 0;
    if (chan >= 0 && chan < 4 && data_array_ptr != 0 && length > 0) {
        WiimoteState state = InputManager::get().get_wiimote_state(chan);

        if (state.err == 0) {

            

            

            
            static uint32_t prev_buttons[4] = {};
            uint32_t hold    = state.buttons;
            uint32_t trigger = hold & ~prev_buttons[chan];  
            uint32_t release = ~hold & prev_buttons[chan];  
            prev_buttons[chan] = hold;

            constexpr uint32_t kpad_status_size = 0x84;
            for (uint32_t offset = 0; offset < kpad_status_size; offset += 4)
                ctx.mmu.write32(data_array_ptr + offset, 0);

            const auto write_float = [&](uint32_t offset, float value) {
                ctx.mmu.write32(data_array_ptr + offset, std::bit_cast<uint32_t>(value));
            };
            ctx.mmu.write32(data_array_ptr + 0x00, hold);
            ctx.mmu.write32(data_array_ptr + 0x04, trigger);
            ctx.mmu.write32(data_array_ptr + 0x08, release);
            write_float(0x0C, state.accel_x);
            write_float(0x10, state.accel_y);
            write_float(0x14, state.accel_z);
            write_float(0x20, 2.0f * state.ir_x - 1.0f);
            write_float(0x24, 2.0f * state.ir_y - 1.0f);
            ctx.mmu.write8(data_array_ptr + 0x5E, 1);
            ctx.mmu.write8(data_array_ptr + 0x5F, 2);
            read_count = 1;
        }
    }
    ctx.gpr[3] = read_count;
}

} 
