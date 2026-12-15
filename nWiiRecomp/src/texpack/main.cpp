// nwiitexpack: CLI around nwii_build_texpack() plus a checker.
//   nwiitexpack build <game_dir> <out_dir> [--recipe R] [--threads N]
//   nwiitexpack compare <ref_dir> <dir>        (same names; PSNR of decoded ASTC/PNG)
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "astcenc.h"
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#include "stb_image.h"

#include "nwii/nwii_tools.h"
#include "texpack/pipeline.h"

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

namespace fs = std::filesystem;

static double peak_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
    return pmc.PeakWorkingSetSize / 1048576.0;
#else
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_maxrss / 1024.0;
#endif
}

static void progress(void*, const char* stage, int done, int total, const char* msg) {
    std::printf("[%s] %d/%d %s\n", stage, done, total, msg);
    std::fflush(stdout);
}

// ---- decoding for compare
static bool decode_astc(const fs::path& p, int& w, int& h, std::vector<uint8_t>& rgba) {
    std::ifstream f(p, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() < 16) return false;
    const int bx = d[4], by = d[5];
    w = d[7] | d[8] << 8 | d[9] << 16;
    h = d[10] | d[11] << 8 | d[12] << 16;
    static std::map<std::pair<int, int>, astcenc_context*> ctxs;
    astcenc_context*& ctx = ctxs[{bx, by}];
    if (!ctx) {
        astcenc_config cfg;
        if (astcenc_config_init(ASTCENC_PRF_LDR, unsigned(bx), unsigned(by), 1, ASTCENC_PRE_FASTEST,
                                ASTCENC_FLG_DECOMPRESS_ONLY, &cfg) != ASTCENC_SUCCESS ||
            astcenc_context_alloc(&cfg, 1, &ctx, nullptr) != ASTCENC_SUCCESS)
            return false;
    }
    rgba.assign(size_t(w) * h * 4, 0);
    void* sl[1] = {rgba.data()};
    astcenc_image img{unsigned(w), unsigned(h), 1, ASTCENC_TYPE_U8, sl};
    const astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    const bool ok = astcenc_decompress_image(ctx, d.data() + 16, d.size() - 16, &img, &swz, 0) == ASTCENC_SUCCESS;
    astcenc_decompress_reset(ctx);
    return ok;
}
static bool decode_any(const fs::path& p, int& w, int& h, std::vector<uint8_t>& rgba) {
    if (p.extension() == ".astc") return decode_astc(p, w, h, rgba);
    int n;
    stbi_uc* px = stbi_load(p.string().c_str(), &w, &h, &n, 4);
    if (!px) return false;
    rgba.assign(px, px + size_t(w) * h * 4);
    stbi_image_free(px);
    return true;
}

static std::map<std::string, fs::path> list_pack(const fs::path& dir) {
    std::map<std::string, fs::path> m;
    std::error_code ec;
    for (const char* sub : {"", "mips"})
        for (const auto& e : fs::directory_iterator(dir / sub, ec)) {
            const std::string n = e.path().filename().string();
            if (n.rfind("tex_", 0) != 0) continue;
            const auto ext = e.path().extension().string();
            if (ext != ".astc" && ext != ".png") continue;
            const std::string key = std::string(sub) + (*sub ? "/" : "") + e.path().stem().string();
            auto& slot = m[key];
            if (slot.empty() || ext == ".astc") slot = e.path();  // the runtime prefers ASTC
        }
    return m;
}

static int compare(const fs::path& ref, const fs::path& mine, const fs::path& csv) {
    const auto a = list_pack(ref), b = list_pack(mine);
    int missing = 0, extra = 0, size_diff = 0, bad = 0, identical = 0;
    std::vector<double> ps;
    std::vector<std::pair<double, std::string>> worst;
    std::ofstream out;
    if (!csv.empty()) out.open(csv), out << "file,psnr\n";
    for (const auto& [k, p] : a) {
        auto it = b.find(k);
        if (it == b.end()) {
            if (missing++ < 10) std::printf("missing: %s\n", k.c_str());
            continue;
        }
        int w1, h1, w2, h2;
        std::vector<uint8_t> x, y;
        if (!decode_any(p, w1, h1, x) || !decode_any(it->second, w2, h2, y)) { ++bad; continue; }
        if (w1 != w2 || h1 != h2) {
            if (size_diff++ < 10) std::printf("size differs: %s %dx%d vs %dx%d\n", k.c_str(), w1, h1, w2, h2);
            continue;
        }
        double se = 0;
        for (size_t i = 0; i < x.size(); ++i) se += double(int(x[i]) - int(y[i])) * (int(x[i]) - int(y[i]));
        const double mse = se / double(x.size());
        const double psnr = mse == 0 ? 999.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
        if (mse == 0) ++identical;
        ps.push_back(psnr);
        worst.emplace_back(psnr, k);
        if (out) out << k << "," << psnr << "\n";
    }
    for (const auto& [k, p] : b)
        if (!a.count(k) && extra++ < 10) std::printf("extra: %s\n", k.c_str());
    std::sort(ps.begin(), ps.end());
    std::sort(worst.begin(), worst.end());
    std::printf("ref %zu, mine %zu, compared %zu, missing %d, extra %d, size-diff %d, undecodable %d\n", a.size(),
                b.size(), ps.size(), missing, extra, size_diff, bad);
    if (!ps.empty()) {
        const size_t below = size_t(std::count_if(ps.begin(), ps.end(), [](double v) { return v < 40.0; }));
        std::printf("PSNR dB: min %.2f, p1 %.2f, median %.2f (999 = identical), identical %d, below 40: %zu\n", ps.front(),
                    ps[ps.size() / 100], ps[ps.size() / 2], identical, below);
        for (size_t i = 0; i < worst.size() && i < 8; ++i)
            std::printf("  worst %.2f %s\n", worst[i].first, worst[i].second.c_str());
    }
    return (missing || extra || size_diff || bad) ? 2 : 0;
}

int main(int argc, char** argv) {
    if (argc >= 4 && !std::strcmp(argv[1], "build")) {
        const char* recipe = nullptr;
        int threads = 0;
        for (int i = 4; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--recipe") && i + 1 < argc) recipe = argv[++i];
            else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc) threads = std::atoi(argv[++i]);
        }
        const auto t0 = std::chrono::steady_clock::now();
        const int rc = nwii_build_texpack(argv[2], argv[3], recipe, threads, progress, nullptr);
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (rc) std::fprintf(stderr, "error: %s\n", nwii_last_error());
        std::printf("time %.1f s, peak RAM %.0f MB\n", s, peak_mb());
        return rc;
    }
    // encode <png> <out.astc> <block> <quality> [perceptual] [rgb1] [a1] [cw4]: astc_encode() alone (testing)
    if (argc >= 6 && !std::strcmp(argv[1], "encode")) {
        nwii::tex::AstcSpec sp;
        sp.bx = sp.by = std::atoi(argv[4]);
        sp.quality = float(std::atof(argv[5]));
        for (int i = 6; i < argc; ++i) {
            if (!std::strcmp(argv[i], "perceptual")) sp.perceptual = true;
            if (!std::strcmp(argv[i], "rgb1")) sp.rgb1 = true;
            if (!std::strcmp(argv[i], "a1")) sp.a_radius = 1;
            if (!std::strcmp(argv[i], "cw4")) sp.cw[3] = 4.f;
        }
        nwii::tex::OutImage im;
        if (!decode_any(argv[2], im.w, im.h, im.rgba)) return 1;
        std::vector<uint8_t> f;
        std::string err;
        if (!nwii::tex::astc_encode(sp, im, f, err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
        std::ofstream(argv[3], std::ios::binary).write(reinterpret_cast<const char*>(f.data()), std::streamsize(f.size()));
        return 0;
    }
    if (argc >= 4 && !std::strcmp(argv[1], "compare")) return compare(argv[2], argv[3], argc > 4 ? argv[4] : "");
    std::fprintf(stderr,
                 "usage: nwiitexpack build <game_dir> <out_dir> [--recipe R] [--threads N]\n"
                 "       nwiitexpack compare <ref_dir> <dir> [psnr.csv]\n");
    return 1;
}
