// Audio output: the game's 32 kHz AI stream, resampled natively to the
// device's rate (48 kHz on the Huawei tablet, where AudioFlinger mixes in
// float at 48 kHz with 960-frame periods) and pulled by SDL's callback.
//
// Resampling uses a windowed-sinc polyphase filter. A small rate control
// keeps the buffered amount near its target: if the game produces audio a
// little faster or slower than real time, the read speed moves by at most
// 0.5 %, which is inaudible, instead of running dry (clicks) or piling up
// (growing latency).

#include "audio_out.h"
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include <iostream>
#include <vector>

namespace nwii::runtime::hw {
size_t dsp_audio_pull(int16_t* out, size_t frames);
uint64_t dsp_audio_rate();
}

namespace nwii::runtime::audio {

namespace {

constexpr int kInputRate = 32000;
constexpr double kPi = 3.14159265358979323846;
constexpr int kTaps = 16;      // filter taps per phase
constexpr int kPhases = 256;   // fractional positions per input sample

SDL_AudioDeviceID g_device = 0;
int g_output_rate = 48000;
std::vector<float> g_filter;   // [kPhases + 1][kTaps]

// Input history for the filter (stereo, float) and read position.
std::vector<float> g_history;  // interleaved L, R
double g_position = 0.0;       // fractional index into g_history frames

std::atomic<uint64_t> g_frames_out{0}, g_underruns{0};
std::atomic<int> g_buffered{0};
std::atomic<int> g_peak_in{0}, g_peak_out{0}; // max |sample| * 32768 since last stats
float g_last[2] = {0, 0};
// After running dry, output stays silent until the queue is back near its
// target, then fades in. Resuming at once left almost no cushion, so the next
// hiccup of the game thread ran dry again, and every restart jumped from the
// faded tail straight to the new signal: the clicks and noise bursts heard
// once the game thread stopped idling between frames.
bool g_refilling = true;
int g_fade_in = 0;                 // output frames of fade-in still to apply
constexpr int kFadeFrames = 480;   // 10 ms at 48 kHz

// Diagnostics: with files/audio_dump present, the first 30 s (or the number
// of seconds written in it) of the game's
// 32 kHz output (s16 stereo, host byte order) go to files/audio_in.raw.
std::FILE* g_dump = nullptr;
uint64_t g_dumped = 0;
uint64_t g_dump_seconds = 30; // a number in files/audio_dump overrides it

void build_filter() {
    // Low-pass at 0.45 of the input rate (14.4 kHz), Blackman window.
    g_filter.assign(size_t(kPhases + 1) * kTaps, 0.0f);
    const double cutoff = 0.45 * 2.0; // relative to input Nyquist
    for (int p = 0; p <= kPhases; ++p) {
        double sum = 0.0;
        for (int t = 0; t < kTaps; ++t) {
            const double x = double(t - kTaps / 2 + 1) - double(p) / kPhases;
            const double sinc = x == 0.0 ? 1.0 : std::sin(kPi * cutoff * x) / (kPi * cutoff * x);
            const double w = 0.42 + 0.5 * std::cos(kPi * x / (kTaps / 2)) +
                             0.08 * std::cos(2.0 * kPi * x / (kTaps / 2));
            const double v = std::abs(x) >= kTaps / 2 ? 0.0 : sinc * w;
            g_filter[size_t(p) * kTaps + t] = float(v);
            sum += v;
        }
        for (int t = 0; t < kTaps; ++t) g_filter[size_t(p) * kTaps + t] = float(g_filter[size_t(p) * kTaps + t] / sum);
    }
}

void callback(void*, Uint8* stream, int bytes) {
    float* out = reinterpret_cast<float*>(stream);
    const int frames = bytes / int(sizeof(float) * 2);

    // Pull everything the game has produced into the history.
    int16_t chunk[2048 * 2];
    for (;;) {
        const size_t got = nwii::runtime::hw::dsp_audio_pull(chunk, 2048);
        if (g_dump && got > 0) {
            std::fwrite(chunk, sizeof(int16_t) * 2, got, g_dump);
            g_dumped += got;
            if (g_dumped >= uint64_t(kInputRate) * g_dump_seconds) {
                std::fclose(g_dump);
                g_dump = nullptr;
            }
        }
        int peak = g_peak_in.load(std::memory_order_relaxed);
        for (size_t i = 0; i < got * 2; ++i) {
            g_history.push_back(chunk[i] / 32768.0f);
            peak = std::max(peak, std::abs(int(chunk[i])));
        }
        g_peak_in.store(peak, std::memory_order_relaxed);
        if (got < 2048) break;
    }

    const double target = kInputRate * 0.08; // keep ~80 ms of input queued
    const int have = int(g_history.size() / 2) - int(g_position);
    const double error = (have - target) / target;
    const double adjust = std::clamp(error * 0.005, -0.005, 0.005);
    const double step = double(kInputRate) / g_output_rate * (1.0 + adjust);
    g_buffered = have;

    if (g_refilling) {
        if (have >= int(target * 0.75)) {
            g_refilling = false;
            g_fade_in = kFadeFrames;
        } else {
            for (int i = 0; i < frames; ++i) {
                g_last[0] *= 0.995f;
                g_last[1] *= 0.995f;
                out[i * 2] = g_last[0];
                out[i * 2 + 1] = g_last[1];
            }
            return;
        }
    }

    int written = 0;
    for (; written < frames; ++written) {
        const int base = int(g_position);
        if (base + kTaps > int(g_history.size() / 2)) break; // ran dry
        const int phase = int((g_position - base) * kPhases);
        const float* f = &g_filter[size_t(phase) * kTaps];
        const float* h = &g_history[size_t(base) * 2];
        float l = 0.0f, r = 0.0f;
        for (int t = 0; t < kTaps; ++t) {
            l += f[t] * h[t * 2];
            r += f[t] * h[t * 2 + 1];
        }
        if (g_fade_in > 0) {
            const float g = 1.0f - float(g_fade_in) / kFadeFrames;
            l *= g;
            r *= g;
            --g_fade_in;
        }
        out[written * 2] = g_last[0] = l;
        out[written * 2 + 1] = g_last[1] = r;
        g_position += step;
    }
    if (written < frames) {
        // Underrun: fade the last value out instead of a hard click, and
        // wait for the queue to refill before playing again.
        ++g_underruns;
        g_refilling = true;
        for (int i = written; i < frames; ++i) {
            g_last[0] *= 0.995f;
            g_last[1] *= 0.995f;
            out[i * 2] = g_last[0];
            out[i * 2 + 1] = g_last[1];
        }
    }
    g_frames_out += uint64_t(written);
    {
        float peak = 0.0f;
        for (int i = 0; i < frames * 2; ++i) peak = std::max(peak, std::fabs(out[i]));
        g_peak_out.store(std::max(g_peak_out.load(std::memory_order_relaxed), int(peak * 32768.0f)),
                         std::memory_order_relaxed);
    }

    // Drop consumed input, keeping the filter's look-back. Done in batches
    // so the audio thread does not move memory on every callback.
    const int consumed = std::max(0, int(g_position) - 1);
    if (consumed >= 4096) {
        g_history.erase(g_history.begin(), g_history.begin() + size_t(consumed) * 2);
        g_position -= consumed;
    }
    // Hard cap: never keep more than half a second of input.
    const int excess = int(g_history.size() / 2) - kInputRate / 2;
    if (excess > 0) g_history.erase(g_history.begin(), g_history.begin() + size_t(excess) * 2);
}

}

bool open() {
    build_filter();
#ifdef __ANDROID__
    if (const char* dir = SDL_AndroidGetInternalStoragePath()) {
        const std::string flag = std::string(dir) + "/audio_dump";
        if (std::FILE* f = std::fopen(flag.c_str(), "rb")) {
            unsigned secs = 0;
            if (std::fscanf(f, "%u", &secs) == 1 && secs > 0) g_dump_seconds = secs;
            std::fclose(f);
            g_dump = std::fopen((std::string(dir) + "/audio_in.raw").c_str(), "wb");
        }
    }
#endif
    g_history.reserve(size_t(kInputRate) * 2); // 1 s stereo: no reallocations
    SDL_AudioSpec want{}, have{};
    want.freq = 48000;
    want.format = AUDIO_F32SYS;
    want.channels = 2;
    want.samples = 960; // one AudioFlinger period on the tablet
    want.callback = callback;
    g_device = SDL_OpenAudioDevice(nullptr, 0, &want, &have,
                                   SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_SAMPLES_CHANGE);
    if (!g_device) {
        std::cout << "[Audio] open failed: " << SDL_GetError() << std::endl;
        return false;
    }
    g_output_rate = have.freq;
    std::cout << "[Audio] output " << have.freq << " Hz, " << have.samples
              << " frames per period, float stereo" << std::endl;
    SDL_PauseAudioDevice(g_device, 0);
    return true;
}

void close() {
    if (g_device) SDL_CloseAudioDevice(g_device);
    g_device = 0;
}

void pause(bool paused) {
    if (g_device) SDL_PauseAudioDevice(g_device, paused ? 1 : 0);
}

std::string stats() {
    static uint64_t last_out = 0;
    const uint64_t out = g_frames_out.load();
    char buf[192];
    std::snprintf(buf, sizeof(buf), "audio in=%llu/s out=%llu/s queued=%d underruns=%llu peak_in=%d peak_out=%d",
                  (unsigned long long)nwii::runtime::hw::dsp_audio_rate(),
                  (unsigned long long)((out - last_out) / 5), g_buffered.load(),
                  (unsigned long long)g_underruns.load(), g_peak_in.exchange(0), g_peak_out.exchange(0));
    last_out = out;
    return buf;
}

}
