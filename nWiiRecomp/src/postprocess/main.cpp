// nwiipostprocess CLI: C++ port of tools/postprocess.py.
//   nwiipostprocess <export dir> [--recipe file.toml] [--threads N] [--quiet]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "postprocess.h"

static void print_progress(void* user, const char* stage, int done, int total, const char*) {
    if (user) return;  // quiet
    std::fprintf(stderr, "\r%s %d/%d   ", stage, done, total);
}

int main(int argc, char** argv) {
    std::string dir, recipe;
    int threads = 0;
    bool quiet = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--recipe") && i + 1 < argc) recipe = argv[++i];
        else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc) threads = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--quiet")) quiet = true;
        else if (dir.empty()) dir = argv[i];
        else {
            std::fprintf(stderr, "usage: nwiipostprocess <export dir> [--recipe f.toml] [--threads N]\n");
            return 2;
        }
    }
    if (dir.empty()) {
        std::fprintf(stderr, "usage: nwiipostprocess <export dir> [--recipe f.toml] [--threads N]\n");
        return 2;
    }
    using namespace nwii::pp;
    try {
        Recipe r;
        Options o;
        o.threads = threads;
        o.cb = print_progress;
        o.user = quiet ? &o : nullptr;
        if (!recipe.empty()) load_recipe(recipe, r, o);
        const auto t0 = std::chrono::steady_clock::now();
        const Stats st = run(dir, r, o);
        const double sec =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (!quiet) std::fprintf(stderr, "\n");
        std::printf("gpr_locals: %ld functions rewritten, %ld left as is\n", st.gpr_done, st.gpr_skip);
        std::printf("indirect_calls: %ld bctrl sites now call their target directly\n", st.bctrl);
        std::printf("abi_reload: full reload kept for %ld functions\n", st.abi_unsafe);
        std::printf("abi_reload: %ld call sites reload only volatile registers\n", st.abi_sites);
        std::printf("lazy_flush: %ld call sites, %ld register stores removed\n", st.lazy_sites, st.lazy_saved);
        std::printf("entry_fast: %ld entry tests, %ld trace hooks, %ld stack/small-data accesses\n",
                    st.entry_sw, st.entry_tr, st.entry_ram);
        std::printf("frame_pacing: %ld beginFrame loop(s) patched\n", st.frame);
        std::printf("native_math: %ld routine(s) hooked\n", st.native);
        std::printf("tail_calls: %ld direct and %ld indirect tail calls now called in place\n",
                    st.tail_d, st.tail_i);
        std::printf("indirect_ic: %ld indirect call sites with an inline cache\n", st.ic);
        std::printf("postprocess: %.2f s\n", sec);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "\nnwiipostprocess: %s\n", e.what());
        return 1;
    }
}
