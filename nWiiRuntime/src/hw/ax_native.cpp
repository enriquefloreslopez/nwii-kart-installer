// Native implementation of the Wii AX audio microcode.
//
// The game's AX library (recompiled) fills voice parameter blocks (PBs) in
// RAM and sends the DSP a command list each 3 ms audio frame. Instead of
// emulating the DSP, this code does the microcode's job directly: it walks
// the PB list, decodes ADPCM/PCM, resamples, applies the volume envelope and
// filters, mixes into the main and aux buses, and writes the stereo frame
// that the AI DMA plays. Behaviour follows Dolphin's AX HLE (AXWii.cpp,
// AXVoice.h), without the Wii Remote speaker path.

#include "runtime/cpu_context.h"
#include "runtime/env.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <iostream>

namespace nwii::runtime {
extern MMU* g_mmu;
}

namespace nwii::runtime::hw {

namespace {

constexpr int kSamples = 96; // 3 ms at 32 kHz

enum Bus { MainL, MainR, MainS, AuxAL, AuxAR, AuxAS, AuxBL, AuxBR, AuxBS, AuxCL, AuxCR, AuxCS, kBuses };
int32_t g_bus[kBuses][kSamples];
uint16_t g_last_main_volume = 0x8000;
uint16_t g_last_aux_volume[3] = {0x8000, 0x8000, 0x8000};

// PB layout: the "updates" block (5 words) exists only in some AX versions.
// Detected from the first running voice; -1 = unknown.
int g_updates_words = -1;

inline uint16_t rd16(uint32_t a) { return g_mmu->read16(a); }
inline void wr16(uint32_t a, uint16_t v) { g_mmu->write16(a, v); }
inline int32_t rd32(uint32_t a) { return int32_t(g_mmu->read32(a)); }
inline void wr32(uint32_t a, int32_t v) { g_mmu->write32(a, uint32_t(v)); }
inline int16_t clamp16(int64_t v) { return int16_t(std::clamp<int64_t>(v, -32768, 32767)); }

// Word offsets inside an AXPBWii.
struct Layout {
    int vol_env, audio, adpcm, src, loop_info, lpf, biquad;
    explicit Layout(int updates) {
        const int d = updates;
        vol_env = 53 + d;
        audio = 55 + d;
        adpcm = 63 + d;
        src = 83 + d;
        loop_info = 90 + d;
        lpf = 93 + d;
        biquad = 97 + d;
    }
};

bool plausible_voice(const uint16_t* pb, int updates) {
    const Layout l(updates);
    const uint16_t looping = pb[l.audio], format = pb[l.audio + 1];
    if (looping > 1 || (format != 0 && format != 0x0A && format != 0x19)) return false;
    const uint32_t end = uint32_t(pb[l.audio + 4]) << 16 | pb[l.audio + 5];
    const uint32_t cur = uint32_t(pb[l.audio + 6]) << 16 | pb[l.audio + 7];
    return end != 0 && cur != 0;
}

// The DSP's sample accelerator: reads one sample, advancing through ADPCM
// frames (8 bytes: header + 14 nibbles) or PCM, and handles loop / end.
struct Accelerator {
    uint32_t cur, start, end;
    uint16_t format, pred_scale;
    int16_t yn1, yn2;
    const int16_t* coefs;
    bool looping, stream;
    uint16_t loop_pred_scale;
    int16_t loop_yn1, loop_yn2;
    bool running = true;

    int16_t read() {
        if (!running) return 0;
        int16_t value = 0;
        switch (format) {
        case 0x00: { // ADPCM, addresses in nibbles
            if ((cur & 15) == 0) {
                pred_scale = g_mmu->read8(cur >> 1);
                cur += 2;
            }
            const uint8_t byte = g_mmu->read8(cur >> 1);
            int nibble = (cur & 1) ? (byte & 0xF) : (byte >> 4);
            if (nibble >= 8) nibble -= 16;
            const int scale = 1 << (pred_scale & 0xF);
            const int index = (pred_scale >> 4) & 7;
            const int32_t sample = scale * nibble +
                ((0x400 + coefs[index * 2] * yn1 + coefs[index * 2 + 1] * yn2) >> 11);
            value = clamp16(sample);
            yn2 = yn1;
            yn1 = value;
            break;
        }
        case 0x0A: // PCM16, addresses in samples
            value = int16_t(rd16(cur * 2));
            break;
        case 0x19: // PCM8, addresses in bytes
            value = int16_t(int8_t(g_mmu->read8(cur)) << 8);
            break;
        default:
            running = false;
            return 0;
        }
        if (cur == end) {
            if (looping) {
                cur = start;
                pred_scale = loop_pred_scale;
                if (!stream) {
                    yn1 = loop_yn1;
                    yn2 = loop_yn2;
                }
            } else {
                running = false;
            }
        } else {
            ++cur;
        }
        return value;
    }
};

void mix_add(int32_t* out, const int16_t* in, uint16_t* volume, int16_t delta, bool ramp) {
    uint16_t v = *volume;
    for (int i = 0; i < kSamples; ++i) {
        out[i] += clamp16((int32_t(in[i]) * v) >> 15);
        if (ramp) v = uint16_t(v + delta);
    }
    *volume = v;
}

// 4-tap polyphase SRC table (128 phases). The DSP's own table is in its
// ROM, which we do not have: a Catmull-Rom kernel stands in for it (written
// with Nemotron Ultra). Taps apply to hist[0..3]; the output lies between
// hist[1] and hist[2] (one input sample of delay, like a centred kernel),
// phase 0 gives hist[1] exactly. Each phase sums to 32768.
static const auto g_polyphase = [] {
    std::array<std::array<int16_t, 4>, 128> t{};
    for (int p = 0; p < 128; ++p) {
        const double x = p / 128.0, x2 = x * x, x3 = x2 * x;
        const double w[4] = {-0.5 * x3 + x2 - 0.5 * x, 1.5 * x3 - 2.5 * x2 + 1.0,
                             -1.5 * x3 + 2.0 * x2 + 0.5 * x, 0.5 * x3 - 0.5 * x2};
        int32_t taps[4], sum = 0, big = 0;
        for (int k = 0; k < 4; ++k) {
            taps[k] = int32_t(std::lround(w[k] * 32768.0));
            sum += taps[k];
            if (std::abs(taps[k]) > std::abs(taps[big])) big = k;
        }
        taps[big] += 32768 - sum;
        for (int k = 0; k < 4; ++k)
            t[p][k] = int16_t(std::clamp<int32_t>(taps[k], -32768, 32767));
    }
    return t;
}();

void process_voice(uint32_t pb_addr, uint16_t* pb, const Layout& l) {
    Accelerator acc;
    acc.looping = pb[l.audio] == 1;
    acc.format = pb[l.audio + 1];
    acc.start = uint32_t(pb[l.audio + 2]) << 16 | pb[l.audio + 3];
    acc.end = uint32_t(pb[l.audio + 4]) << 16 | pb[l.audio + 5];
    acc.cur = uint32_t(pb[l.audio + 6]) << 16 | pb[l.audio + 7];
    acc.coefs = reinterpret_cast<const int16_t*>(&pb[l.adpcm]);
    acc.pred_scale = pb[l.adpcm + 17];
    acc.yn1 = int16_t(pb[l.adpcm + 18]);
    acc.yn2 = int16_t(pb[l.adpcm + 19]);
    acc.stream = pb[9] == 1;
    acc.loop_pred_scale = pb[l.loop_info];
    acc.loop_yn1 = int16_t(pb[l.loop_info + 1]);
    acc.loop_yn2 = int16_t(pb[l.loop_info + 2]);

    // Resampling (16.16 ratio): pb[4] 0 polyphase, 1 linear, 2 none.
    // NWII_AXLINEAR=1 uses linear for polyphase voices too (the old path).
    static const bool s_linear_only = NWII_GETENV("NWII_AXLINEAR") != nullptr;
    int16_t samples[kSamples];
    const uint32_t ratio = uint32_t(pb[l.src]) << 16 | pb[l.src + 1];
    uint32_t pos = pb[l.src + 2];
    int16_t hist[4];
    for (int i = 0; i < 4; ++i) hist[i] = int16_t(pb[l.src + 3 + i]);
    if (pb[4] == 2) { // nearest: one input sample per output sample
        for (int i = 0; i < kSamples; ++i) samples[i] = acc.read();
    } else if (pb[4] == 0 && !s_linear_only) {
        for (int i = 0; i < kSamples; ++i) {
            pos += ratio;
            while (pos >= 0x10000) {
                hist[0] = hist[1]; hist[1] = hist[2]; hist[2] = hist[3];
                hist[3] = acc.read();
                pos -= 0x10000;
            }
            const auto& c = g_polyphase[(pos >> 9) & 0x7F];
            samples[i] = clamp16((int32_t(c[0]) * hist[0] + int32_t(c[1]) * hist[1] +
                                  int32_t(c[2]) * hist[2] + int32_t(c[3]) * hist[3]) >> 15);
        }
    } else {
        for (int i = 0; i < kSamples; ++i) {
            pos += ratio;
            while (pos >= 0x10000) {
                hist[0] = hist[1]; hist[1] = hist[2]; hist[2] = hist[3];
                hist[3] = acc.read();
                pos -= 0x10000;
            }
            const int32_t frac = int32_t(pos & 0xFFFF);
            samples[i] = int16_t(hist[2] + ((int32_t(hist[3] - hist[2]) * frac) >> 16));
        }
    }
    pb[l.src + 2] = uint16_t(pos & 0xFFFF);
    for (int i = 0; i < 4; ++i) pb[l.src + 3 + i] = uint16_t(hist[i]);

    // Volume envelope.
    uint16_t env = pb[l.vol_env];
    const int16_t env_delta = int16_t(pb[l.vol_env + 1]);
    for (int i = 0; i < kSamples; ++i) {
        samples[i] = clamp16((int32_t(samples[i]) * env) >> 15);
        env = uint16_t(env + env_delta);
    }
    pb[l.vol_env] = env;

    // One-pole low-pass filter.
    if (pb[l.lpf]) {
        int16_t yn1 = int16_t(pb[l.lpf + 1]);
        const int32_t a0 = pb[l.lpf + 2], b0 = int16_t(pb[l.lpf + 3]);
        for (int i = 0; i < kSamples; ++i)
            samples[i] = yn1 = clamp16((a0 * samples[i] + b0 * yn1) >> 15);
        pb[l.lpf + 1] = uint16_t(yn1);
    }
    // Biquad (only in the layout without the updates block).
    if (g_updates_words == 0 && pb[l.biquad]) {
        int16_t* q = reinterpret_cast<int16_t*>(&pb[l.biquad]);
        int16_t xn1 = q[1], xn2 = q[2], yn1 = q[3], yn2 = q[4];
        for (int i = 0; i < kSamples; ++i) {
            const int16_t xn0 = samples[i];
            int64_t t = int64_t(q[5]) * xn0 + int64_t(q[6]) * xn1 + int64_t(q[7]) * xn2 +
                        int64_t(q[8]) * yn1 + int64_t(q[9]) * yn2;
            t <<= 2;
            t += (t & 0x10000) ? 0x8000 : 0x7FFF;
            t >>= 16;
            const int16_t yn0 = clamp16(t);
            xn2 = xn1; xn1 = xn0; yn2 = yn1; yn1 = yn0;
            samples[i] = yn0;
        }
        q[1] = xn1; q[2] = xn2; q[3] = yn1; q[4] = yn2;
    }

    // Mixer: (enable bit, ramp bit, mixer word, bus) per channel.
    const uint32_t control = uint32_t(pb[6]) << 16 | pb[7];
    struct Channel { uint32_t enable, ramp; int word; Bus bus; };
    static constexpr Channel channels[] = {
        {0x1, 0x4, 10, MainL},          {0x2, 0x4, 12, MainR},
        {0x8, 0x10, 26, MainS},         {0x10000, 0x40000, 14, AuxAL},
        {0x20000, 0x40000, 16, AuxAR},  {0x80000, 0x100000, 28, AuxAS},
        {0x200000, 0x800000, 18, AuxBL}, {0x400000, 0x800000, 20, AuxBR},
        {0x1000000, 0x2000000, 30, AuxBS}, {0x4000000, 0x10000000, 22, AuxCL},
        {0x8000000, 0x10000000, 24, AuxCR}, {0x20000000, 0x40000000, 32, AuxCS},
    };
    for (const auto& c : channels) {
        if (!(control & c.enable)) continue;
        mix_add(g_bus[c.bus], samples, &pb[c.word], int16_t(pb[c.word + 1]),
                (control & c.ramp) != 0);
    }

    // Accelerator state back into the PB.
    pb[l.audio + 6] = uint16_t(acc.cur >> 16);
    pb[l.audio + 7] = uint16_t(acc.cur);
    pb[l.adpcm + 17] = acc.pred_scale;
    pb[l.adpcm + 18] = uint16_t(acc.yn1);
    pb[l.adpcm + 19] = uint16_t(acc.yn2);
    if (!acc.running) pb[8] = 0;
    (void)pb_addr;
}

void process_pb_list(uint32_t addr) {
    constexpr int kWords = 0x9C; // enough for every field used here
    uint16_t pb[kWords];
    for (int guard = 0; addr && guard < 512; ++guard) {
        for (int i = 0; i < kWords; ++i) pb[i] = rd16(addr + i * 2);
        if (pb[8] == 1) {
            if (g_updates_words < 0) {
                if (plausible_voice(pb, 0)) g_updates_words = 0;
                else if (plausible_voice(pb, 5)) g_updates_words = 5;
                if (g_updates_words >= 0)
                    std::cout << "[AX] native mixer: PB layout with" << (g_updates_words ? "" : "out")
                              << " update block" << std::endl;
            }
            if (g_updates_words >= 0) {
                const Layout l(g_updates_words);
                process_voice(addr, pb, l);
                // Write back only what the microcode updates: the PB may be
                // shorter than the span read above.
                auto put = [&](int word) { wr16(addr + word * 2, pb[word]); };
                put(8);                                   // running
                for (int w = 10; w < 34; w += 2) put(w);  // mixer volumes
                put(l.vol_env);
                put(l.audio + 6); put(l.audio + 7);       // current address
                for (int w = 17; w < 20; ++w) put(l.adpcm + w);
                for (int w = 2; w < 7; ++w) put(l.src + w);
                put(l.lpf + 1);
                if (g_updates_words == 0)
                    for (int w = 1; w < 5; ++w) put(l.biquad + w);
            }
        }
        addr = uint32_t(pb[0]) << 16 | pb[1];
    }
}

void volume_ramp(uint16_t from, uint16_t to, uint16_t* out) {
    float v = from;
    const float step = (float(to) - float(from)) / kSamples;
    for (int i = 0; i < kSamples; ++i) {
        v += step;
        out[i] = uint16_t(v);
    }
}

void upload(uint32_t addr, const int32_t* bus) {
    for (int i = 0; i < kSamples; ++i) wr32(addr + i * 4, bus[i]);
}

void mix_aux(int aux, uint16_t volume, uint32_t write_addr, uint32_t read_addr) {
    uint16_t ramp[kSamples];
    volume_ramp(g_last_aux_volume[aux], volume, ramp);
    g_last_aux_volume[aux] = volume;
    const int first = AuxAL + aux * 3;
    if (write_addr)
        for (int c = 0; c < 3; ++c) upload(write_addr + c * kSamples * 4, g_bus[first + c]);
    for (int c = 0; c < 3; ++c)
        for (int i = 0; i < kSamples; ++i) {
            const int64_t v = (int32_t)rd32(read_addr + (c * kSamples + i) * 4);  // signed samples
            g_bus[MainL + c][i] += int32_t((v * ramp[i]) >> 15);
        }
}

void upload_aux_mix_lrsc(int aux, uint16_t volume, const uint32_t* addrs) {
    uint16_t ramp[kSamples];
    volume_ramp(g_last_aux_volume[aux], volume, ramp);
    g_last_aux_volume[aux] = volume;
    const int first = AuxAL + aux * 3;
    for (int c = 0; c < 3; ++c) upload(addrs[0] + c * kSamples * 4, g_bus[first + c]);
    upload(addrs[1], g_bus[aux == 1 ? AuxCS : AuxCR]);
    static constexpr Bus dest[4] = {MainL, MainR, MainS, AuxCL};
    for (int m = 0; m < 4; ++m)
        for (int i = 0; i < kSamples; ++i) {
            const int64_t v = (int32_t)rd32(addrs[2 + m] + i * 4);  // signed samples
            g_bus[dest[m]][i] += int32_t((v * ramp[i]) >> 15);
        }
}

void output(uint16_t volume, uint32_t surround_addr, uint32_t lr_addr, bool upload_auxc) {
    uint16_t ramp[kSamples];
    volume_ramp(g_last_main_volume, volume, ramp);
    g_last_main_volume = volume;
    if (surround_addr) {
        upload(surround_addr, g_bus[MainS]);
        if (upload_auxc) upload(surround_addr + kSamples * 4, g_bus[AuxCL]);
    }
    for (int i = 0; i < kSamples; ++i) {
        const int16_t left = clamp16((int64_t(g_bus[MainL][i]) * ramp[i]) >> 15);
        const int16_t right = clamp16((int64_t(g_bus[MainR][i]) * ramp[i]) >> 15);
        // AI DMA frames are right sample first, big endian.
        wr16(lr_addr + i * 4, uint16_t(right));
        wr16(lr_addr + i * 4 + 2, uint16_t(left));
    }
}

}

// Runs one AX command list (new AXWii command set). Returns false when the
// list uses command ids this implementation does not know.
bool ax_run_command_list(uint32_t addr, uint32_t words) {
    if (!g_mmu) return false;
    words = std::min<uint32_t>(words ? words : 512, 512);
    uint32_t pos = 0;
    auto next = [&]() -> uint16_t { return pos < words ? rd16(addr + 2 * pos++) : 0x0E; };
    auto next32 = [&]() -> uint32_t {
        const uint32_t hi = next();
        return hi << 16 | next();
    };
    static bool logged = false;
    while (pos < words) {
        const uint16_t cmd = next();
        switch (cmd) {
        case 0x00: { // SETUP: initial values and deltas of the mixing buses
            const uint32_t setup = next32();
            for (int b = 0; b < kBuses; ++b) {
                const int32_t value = int32_t(uint32_t(rd16(setup + b * 6)) << 16 | rd16(setup + b * 6 + 2));
                const int16_t delta = int16_t(rd16(setup + b * 6 + 4));
                for (int j = 0; j < kSamples; ++j) g_bus[b][j] = value ? value + j * delta : 0;
            }
            break;
        }
        case 0x01: case 0x02: { // ADD_ADD_1_TO_LR / SUB_ADD_1_TO_LR
            const uint32_t src = next32();
            for (int i = 0; i < kSamples; ++i) {
                const int32_t v = rd32(src + i * 4);
                g_bus[MainL][i] += cmd == 0x01 ? v : -v;
                g_bus[MainR][i] += v;
            }
            break;
        }
        case 0x03: { // ADD_SUB_2_TO_LR
            const uint32_t src = next32();
            for (int i = 0; i < kSamples; ++i) {
                g_bus[MainL][i] += rd32(src + i * 4);
                g_bus[MainR][i] -= rd32(src + (kSamples + i) * 4);
            }
            break;
        }
        case 0x04: // PROCESS
            process_pb_list(next32());
            break;
        case 0x05: case 0x06: case 0x07: { // MIX_AUXA/B/C
            const uint16_t volume = next();
            const uint32_t write_addr = next32();
            const uint32_t read_addr = next32();
            mix_aux(cmd - 0x05, volume, write_addr, read_addr);
            break;
        }
        case 0x08: case 0x09: { // UPL_AUXA/B_MIX_LRSC
            const uint16_t volume = next();
            uint32_t addrs[6];
            for (auto& a : addrs) a = next32();
            upload_aux_mix_lrsc(cmd - 0x08, volume, addrs);
            break;
        }
        case 0x0A: // COMPRESSOR: threshold, frames, table address (not applied)
            pos += 4;
            break;
        case 0x0B: case 0x0C: { // OUTPUT / OUTPUT_DPL2
            const uint16_t volume = next();
            const uint32_t surround = next32();
            const uint32_t lr = next32();
            output(volume, surround, lr, cmd == 0x0C);
            break;
        }
        case 0x0D: // WM_OUTPUT: Wii Remote speakers (not emulated)
            pos += 8;
            break;
        case 0x0E: // END
            return true;
        default:
            if (!logged) {
                logged = true;
                std::cout << "[AX] unknown command 0x" << std::hex << cmd << " at word " << std::dec
                          << pos - 1 << std::endl;
            }
            return false;
        }
    }
    return true;
}

}
