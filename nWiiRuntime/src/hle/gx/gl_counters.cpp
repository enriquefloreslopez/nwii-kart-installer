// gl_counters.cpp
#include "runtime/gl_counters.h"
#include "runtime/env.h"
#include <cstdio>
#include <cstdlib>
#include <chrono>

namespace nwii::glc {

Counters g{};

void frame_end() {
    static const bool enabled = []() {
        const char* env = NWII_GETENV("NWII_GLC");
        return env != nullptr && env[0] != '\0';
    }();

    if (!enabled) {
        g = {};
        return;
    }

    static auto window_start = std::chrono::steady_clock::now();
    static uint64_t win_fbo = 0;
    static uint64_t win_blits = 0;
    static uint64_t win_programs = 0;
    static uint64_t win_tex_uploads = 0;
    static uint64_t win_tex_upload_kb = 0;
    static uint64_t win_clears = 0;
    static uint64_t win_draws = 0;
    static uint64_t win_copytex = 0;
    static uint32_t frame_count = 0;
    static uint64_t w_re = 0, w_cv = 0, w_ec = 0, w_dc = 0;

    win_fbo += g.fbo_binds;
    win_blits += g.blits;
    win_programs += g.programs;
    win_tex_uploads += g.tex_uploads;
    win_tex_upload_kb += g.tex_upload_kb;
    win_clears += g.clears;
    win_draws += g.draws;
    win_copytex += g.copytex;
    w_re += g.reinterp; w_cv += g.convert; w_ec += g.efbcopy; w_dc += g.dispcopy;
    frame_count++;

    g = {};

    auto now = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(now - window_start).count();
    if (elapsed >= 5.0) {
        if (frame_count > 0) {
            double fc = static_cast<double>(frame_count);
            std::printf("[GLC] per frame: fbo=%.1f blit=%.1f prog=%.1f texup=%.1f (%.0f KB) clear=%.1f draw=%.1f copytex=%.1f\n",
                        static_cast<double>(win_fbo) / fc,
                        static_cast<double>(win_blits) / fc,
                        static_cast<double>(win_programs) / fc,
                        static_cast<double>(win_tex_uploads) / fc,
                        static_cast<double>(win_tex_upload_kb) / fc,
                        static_cast<double>(win_clears) / fc,
                        static_cast<double>(win_draws) / fc,
                        static_cast<double>(win_copytex) / fc);
            std::printf("[GLC] per frame: reinterpret=%.1f convert=%.1f efbcopy=%.1f dispcopy=%.1f\n", w_re / fc, w_cv / fc, w_ec / fc, w_dc / fc);
            std::fflush(stdout);
        }
        win_fbo = 0;
        win_blits = 0;
        win_programs = 0;
        win_tex_uploads = 0;
        win_tex_upload_kb = 0;
        win_clears = 0;
        win_draws = 0;
        win_copytex = 0;
        frame_count = 0;
        w_re = w_cv = w_ec = w_dc = 0;
        window_start = now;
    }
}

} // namespace nwii::glc

#include "runtime/hitch.h"

namespace nwii::hitch {

Counters g;

bool read_env() {
    const char* e = NWII_GETENV("NWII_HITCHLOG");
    return e != nullptr && e[0] != '\0' && e[0] != '0';
}

void frame_boundary(size_t cmds) {
    if (!enabled()) return;
    static uint64_t last = 0;
    static uint32_t nframe = 0;
    static size_t last_cmds = 0;  // GX commands of the frame being closed
    const size_t prev_cmds = last_cmds;
    last_cmds = cmds;
    const uint64_t now = now_us();
    ++nframe;
    const double ms = last ? (now - last) / 1000.0 : 0.0;
    last = now;
    auto x32 = [](std::atomic<uint32_t>& c) { return c.exchange(0, std::memory_order_relaxed); };
    auto x64 = [](std::atomic<uint64_t>& c) { return c.exchange(0, std::memory_order_relaxed); };
    const uint32_t sh = x32(g.shaders), shb = x32(g.shader_bins), shf = x32(g.shader_flush);
    const uint64_t sh_us = x64(g.shader_us);
    const uint32_t pl = x32(g.packloads), pq = x32(g.pack_queued), ev = x32(g.repl_evict);
    const uint64_t pb = x64(g.pack_bytes), p_us = x64(g.pack_us);
    const uint32_t dec = x32(g.decodes), clr = x32(g.texclears), rw = x32(g.rttwaits);
    const uint64_t d_us = x64(g.decode_us), r_us = x64(g.rtt_us), t_us = x64(g.throttle_us);
    const uint64_t ren_us = x64(g.render_us);
    if (ms <= 50.0) return;
    // The GL counters still hold the frame just finished (frame_end runs next).
    const auto& c = nwii::glc::g;
    std::printf("[HITCH] frame=%u ms=%.1f render=%.1f shaders=%u(%.1fms,bin=%u%s) "
                "packloads=%u(%lluKB,%.1fms,queued=%u,evict=%u) decodes=%u(%.1fms) "
                "texclear=%u efbcopies=%u dispcopies=%u texup=%u(%uKB) draws=%u "
                "rttwait=%u(%.1fms) throttle=%.1fms cmds=%zu\n",
                nframe - 1, ms, ren_us / 1000.0, sh, sh_us / 1000.0, shb, shf ? ",FLUSH" : "",
                pl, (unsigned long long)(pb >> 10), p_us / 1000.0, pq, ev, dec, d_us / 1000.0,
                clr, c.efbcopy, c.dispcopy, c.tex_uploads, c.tex_upload_kb, c.draws,
                rw, r_us / 1000.0, t_us / 1000.0, prev_cmds);
    std::fflush(stdout);
}

}  // namespace nwii::hitch
