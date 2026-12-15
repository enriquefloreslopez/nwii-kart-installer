#include <ctime>
#include <ctime>
#if defined(_WIN32) && !defined(CLOCK_THREAD_CPUTIME_ID)
// Thread CPU time is measured on Android only; Windows reports zero.
#define CLOCK_THREAD_CPUTIME_ID 3
static inline int clock_gettime(int, struct timespec *t) {
  t->tv_sec = 0;
  t->tv_nsec = 0;
  return 0;
}
#endif
#include "runtime/env.h"
#include "runtime/gl_counters.h"
#include "input/input_manager.h"
#include "input/sources/gamepad_source.h"
#include "input/sources/mouse_keyboard_source.h"
#include "input/sources/phone_source.h"
#include "input/sources/script_source.h"
#include "../install/disc_installer.h"
#include "../install/install_screen.h"
#include "audio_out.h"
#include "loader/loader.h"
#include "runtime/config.h"
#include "runtime/cpu_context.h"
#include "runtime/game_abi.h"
#include "runtime/virtual_disc.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <SDL.h>
#include "runtime/gl_api.h"
#include <thread>
#include <unordered_map>
#include <algorithm>
#include <string>
#include <vector>
#ifdef __ANDROID__
#include <dlfcn.h>
#include <sched.h>
#include <unistd.h>
#endif

#include "runtime/gx_state.h"
#include "runtime/hw/hw.h"
#if defined(__clang__) || defined(__GNUC__)
extern "C" int __llvm_profile_write_file(void) __attribute__((weak));
#endif
extern "C" void HeapSampleEnable();
extern "C" void HeapSampleDump();

namespace nwii::runtime {
    namespace hw { extern uint32_t g_vi_top_field_base; }
    extern std::atomic<uint64_t> g_ppc_calls, g_advance_calls;
}
namespace nwii::runtime::gx {
void SetDisplayCopyFramebuffer(GLuint fbo);
int nwii_efb_scale();
GLuint GetDisplayCopyFramebuffer();
}


namespace nwii::runtime {
uint32_t g_debug_pc = 0;
MMU *g_mmu = nullptr;
CPUContext *g_ctx_ptr = nullptr;

bool init(const char *config_path = "config.toml") {
  Config::get().load(config_path);
  hw::register_all_hw(MMIODispatcher::get());
  return true;
}
void shutdown() {}
} 


// Kirin 710 has four Cortex-A73 (2.2 GHz, cpu4-7) and four Cortex-A53.
// The game and render threads go to the cores with the highest maximum
// frequency, read from cpufreq so other big.LITTLE layouts work too.
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>
#pragma comment(lib, "dbghelp.lib")
// Crash report for PC debugging: exception, faulting address and function.
static LONG WINAPI nwii_crash_filter(EXCEPTION_POINTERS *ep) {
  const auto *er = ep->ExceptionRecord;
  std::fprintf(stderr, "[CRASH] code=0x%08lX at %p", er->ExceptionCode, er->ExceptionAddress);
  if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
    std::fprintf(stderr, " %s %p", er->ExceptionInformation[0] ? "write" : "read",
                 (void *)er->ExceptionInformation[1]);
  std::fprintf(stderr, " rva=0x%llx", (unsigned long long)((char *)er->ExceptionAddress - (char *)GetModuleHandleA(nullptr)));
  HANDLE proc = GetCurrentProcess();
  SymInitialize(proc, nullptr, TRUE);
  alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
  auto *sym = reinterpret_cast<SYMBOL_INFO *>(buf);
  sym->SizeOfStruct = sizeof(SYMBOL_INFO);
  sym->MaxNameLen = 255;
  DWORD64 disp = 0;
  if (SymFromAddr(proc, (DWORD64)er->ExceptionAddress, &disp, sym))
    std::fprintf(stderr, " in %s+0x%llx", sym->Name, (unsigned long long)disp);
  // A jump to a null pointer has no function: name the caller instead (the
  // return address is at the top of the stack).
  if (!er->ExceptionAddress) {
    const DWORD64 ret = *(const DWORD64 *)ep->ContextRecord->Rsp;
    if (SymFromAddr(proc, ret, &disp, sym))
      std::fprintf(stderr, " called from %s+0x%llx", sym->Name, (unsigned long long)disp);
    IMAGEHLP_LINE64 line = {};
    line.SizeOfStruct = sizeof(line);
    DWORD ldisp = 0;
    SymSetOptions(SymGetOptions() | SYMOPT_LOAD_LINES);
    if (SymGetLineFromAddr64(proc, ret, &ldisp, &line))
      std::fprintf(stderr, " (%s:%lu)", line.FileName, line.LineNumber);
  }
  std::fputc(10, stderr);
  {  // stack walk from the faulting context
    CONTEXT c = *ep->ContextRecord;
    if (!er->ExceptionAddress) {  // jumped to null: resume from the return address
      c.Rip = *(const DWORD64 *)c.Rsp;
      c.Rsp += 8;
    }
    STACKFRAME64 f = {};
    f.AddrPC.Offset = c.Rip; f.AddrPC.Mode = AddrModeFlat;
    f.AddrFrame.Offset = c.Rbp; f.AddrFrame.Mode = AddrModeFlat;
    f.AddrStack.Offset = c.Rsp; f.AddrStack.Mode = AddrModeFlat;
    for (int i = 0; i < 12; ++i) {
      if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &f, &c, nullptr,
                       SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
        break;
      DWORD64 d2 = 0;
      if (SymFromAddr(proc, f.AddrPC.Offset, &d2, sym))
        std::fprintf(stderr, "  #%d %s+0x%llx\n", i, sym->Name, (unsigned long long)d2);
      else
        std::fprintf(stderr, "  #%d %p\n", i, (void *)f.AddrPC.Offset);
    }
  }
  std::fflush(stderr);
  return EXCEPTION_CONTINUE_SEARCH;
}

// NWII_PROFILE=<start_s>,<seconds>[,<file>]: sample a thread's instruction
// pointer every ~1 ms for that window and print the top functions (needs a
// PDB: the PC build links with /DEBUG). Also used for the render thread.
static void start_sampler(const char *who) {
  const char *spec = std::getenv("NWII_PROFILE");
  if (!spec) return;
  double start = 0, dur = 20;
  std::sscanf(spec, "%lf,%lf", &start, &dur);
  HANDLE th = nullptr;
  DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th, 0, FALSE,
                  DUPLICATE_SAME_ACCESS);
  std::string name = who;
  std::thread([th, start, dur, name] {
    std::this_thread::sleep_for(std::chrono::milliseconds(int64_t(start * 1000)));
    timeBeginPeriod(1);
    std::unordered_map<DWORD64, uint32_t> hits;
    const auto t_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(dur * 1000));
    uint32_t total = 0;
    while (std::chrono::steady_clock::now() < t_end) {
      if (SuspendThread(th) != (DWORD)-1) {
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(th, &c)) { ++hits[c.Rip]; ++total; }
        ResumeThread(th);
      }
      Sleep(1);
    }
    timeEndPeriod(1);
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, nullptr, TRUE);
    std::unordered_map<std::string, uint32_t> by_fn;
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 512] = {};
    auto *sym = reinterpret_cast<SYMBOL_INFO *>(buf);
    for (const auto &[ip, n] : hits) {
      sym->SizeOfStruct = sizeof(SYMBOL_INFO);
      sym->MaxNameLen = 511;
      DWORD64 disp = 0;
      std::string fn = SymFromAddr(proc, ip, &disp, sym) ? std::string(sym->Name) : "?";
      by_fn[fn] += n;
    }
    std::vector<std::pair<uint32_t, std::string>> v;
    for (auto &[f, n] : by_fn) v.push_back({n, f});
    std::sort(v.rbegin(), v.rend());
    std::printf("[PROFILE] %s: %u samples\n", name.c_str(), total);
    for (size_t i = 0; i < v.size() && i < 60; ++i)
      std::printf("[PROFILE] %s %5.1f%% %s\n", name.c_str(), 100.0 * v[i].first / std::max(1u, total),
                  v[i].second.c_str());
    std::fflush(stdout);
  }).detach();
}
#pragma comment(lib, "winmm.lib")
#endif
static int g_game_tid = 0; // the game thread, re-pinned with the render thread

static void pin_to_fast_cores(const char *who, bool quiet = false, int tid = 0) {
#ifdef __ANDROID__
  const int cpus = int(sysconf(_SC_NPROCESSORS_CONF));
  std::vector<long> freq(size_t(std::max(cpus, 0)), 0);
  long best = 0;
  for (int c = 0; c < cpus; ++c) {
    std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(c) + "/cpufreq/cpuinfo_max_freq");
    f >> freq[size_t(c)];
    best = std::max(best, freq[size_t(c)]);
  }
  if (best <= 0) return;
  cpu_set_t set;
  CPU_ZERO(&set);
  int n = 0;
  for (int c = 0; c < cpus; ++c)
    if (freq[size_t(c)] == best) { CPU_SET(c, &set); ++n; }
  const int rc = sched_setaffinity(tid, sizeof(set), &set);
  if (!quiet)
    std::cout << "[Perf] " << who << " pinned to " << n << " fast cores (" << best / 1000
              << " MHz) rc=" << rc << std::endl;
#else
  (void)who;
  (void)quiet;
#endif
}

// Render loop counters, printed as [LOOP] every 5 s.
static uint64_t g_loop_iters = 0, g_loop_vblanks = 0, g_loop_swap_us = 0, g_loop_fifo_us = 0,
                g_loop_fifo_cpu_us = 0;

void cpu_thread_func(nwii::runtime::CPUContext *ctx) {
  nwii::runtime::g_ctx_ptr = ctx;
#ifdef __ANDROID__
  g_game_tid = gettid();
#endif
  pin_to_fast_cores("game thread");
#if defined(_WIN32)
  SetUnhandledExceptionFilter(nwii_crash_filter);
  start_sampler("game");
#endif
  std::cout << "[Thread] CPU Core started. pc=" << std::hex << ctx->pc << " is_running=" << ctx->is_running << std::endl;
  std::flush(std::cout);
  nwii_game()->run_game(ctx);

  
  
  if (!ctx->is_running) {
    std::cout << "[Thread] CPU Core exited: shutdown requested (window closed "
                 "or quit). NOT a crash." << std::endl;
  } else {
    std::cout << "[Thread] CPU Core CRASHED (jumped to 0). Final PC: 0x"
              << std::hex << ctx->pc << ", LR: 0x" << ctx->lr << std::dec
              << std::endl;
  }
}

int main(int argc, char **argv) {
  // NWII_INSTALL_RVZ=<image> NWII_INSTALL_OUT=<dir>: extract a disc image
  // the way the Android installer does, then exit (used to test it on PC).
  if (const char *rvz = NWII_GETENV("NWII_INSTALL_RVZ")) {
    const char *out = NWII_GETENV("NWII_INSTALL_OUT");
    std::string error;
    int last = -1;
    const bool ok = nwii::install::install_rvz(
        rvz, out ? out : "game",
        [&](const nwii::install::InstallProgress &p) {
          const int pct = p.total_bytes ? int(p.done_bytes * 100 / p.total_bytes) : 0;
          if (pct != last && pct % 5 == 0) {
            last = pct;
            std::cout << "[Install] " << pct << "% " << p.done_files << "/" << p.total_files
                      << " " << p.current << std::endl;
          }
          return true;
        },
        error);
    std::cout << "[Install] " << (ok ? "done" : "failed: " + error) << std::endl;
    return ok ? 0 : 1;
  }
#ifdef __ANDROID__
  const char* storage = SDL_AndroidGetInternalStoragePath();
  if (!storage) {
    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Internal storage unavailable: %s", SDL_GetError());
    return 1;
  }
  const auto internal_dir = std::filesystem::path(storage);
  if (std::ifstream diagnostics{internal_dir / "diagnostics"}; diagnostics) {
    const std::string path = (internal_dir / "boot.log").string();
    if (std::freopen(path.c_str(), "w", stdout)) {
      std::setvbuf(stdout, nullptr, _IOLBF, 0);
      dup2(fileno(stdout), fileno(stderr));
      if (std::filesystem::exists(internal_dir / "headless"))
        setenv("NWII_HEADLESS", "1", 1);
      setenv("NWII_SAMPLE", "1", 1);
      std::string trace_addresses;
      if (std::getline(diagnostics, trace_addresses) && !trace_addresses.empty()) {
        setenv("NWII_TRACE_ONLY", trace_addresses.c_str(), 1);
        nwii::runtime::g_trace_calls = true;
      }
    }
  } else if (std::filesystem::exists(internal_dir / "statlog")) {
    // files/statlog: the [LOOP]/[AUDIO] lines into boot.log at full speed
    // (diagnostics also sets NWII_SAMPLE, which slows the game thread down):
    // measures the frame rate a player gets.
    const std::string path = (internal_dir / "boot.log").string();
    if (std::freopen(path.c_str(), "w", stdout)) {
      std::setvbuf(stdout, nullptr, _IOLBF, 0);
      dup2(fileno(stdout), fileno(stderr));
    }
  }
  // files/env: NAME=VALUE debug switches, one per line (the NWII_* variables
  // used on PC), so experiments can run on the device without a rebuild.
  if (std::ifstream env_file{internal_dir / "env"}; env_file) {
    std::string line;
    while (std::getline(env_file, line)) {
      const auto eq = line.find('=');
      if (eq != std::string::npos && eq > 0)
        setenv(line.substr(0, eq).c_str(), line.substr(eq + 1).c_str(), 1);
    }
  }
  HeapSampleEnable();
  std::filesystem::path game_path = internal_dir / "game";
  if (!std::filesystem::exists(game_path / "sys" / "main.dol")) {
    if (const char* external = SDL_AndroidGetExternalStoragePath()) {
      const auto external_game = std::filesystem::path(external) / "game";
      std::error_code error;
      if (std::filesystem::exists(external_game / "sys" / "main.dol", error))
        game_path = external_game;
    }
  }
  std::string game_dir = game_path.string();
  const std::string config_path = (internal_dir / "config.toml").string();
#else
  if (argc < 2) {
    std::cerr << "Usage: " << argv[0]
              << " <path_to_unpacked_game_dir> [config_path]\n";
    return 1;
  }

  std::string game_dir = argv[1];
  const std::string config_path = (argc >= 3) ? argv[2] : "config.toml";
#endif
  if (!nwii::runtime::init(config_path.c_str()))
    return 1;
  nwii::runtime::Config::get().game_dir = game_dir;

  {
    using namespace nwii::runtime::input;
    auto& im = InputManager::get();
    im.clear_sources();
    int mode = nwii::runtime::Config::get().input_mode;
    switch (mode) {
    case 1: 
      std::cout << "[Input] Mode 1 (Bluetooth Wiimote) not implemented, "
                   "falling back to keyboard+mouse" << std::endl;
      im.add_source(std::make_unique<MouseKeyboardSource>());
      break;
    case 2: 
    case 3: 
    case 4: 
      im.add_source(std::make_unique<GamepadSource>());
      
      im.add_source(std::make_unique<MouseKeyboardSource>());
      break;
    case 5: 
      im.add_source(std::make_unique<PhoneSource>());
      im.add_source(std::make_unique<MouseKeyboardSource>());
      break;
    case 7: 
      std::cout << "[Input] Mode 7 (touch): using pointer-as-touch mapping"
                << std::endl;
      im.add_source(std::make_unique<MouseKeyboardSource>());
      break;
    case 6:
    default:
      im.add_source(std::make_unique<MouseKeyboardSource>());
      // NWII_NOGAMEPAD: unattended runs ignore physical controllers, whose
      // input (or drift) sends the game down other menus.
      if (!NWII_GETENV("NWII_NOGAMEPAD"))
        im.add_source(std::make_unique<GamepadSource>());
      break;
    }
    // Unattended tests replay timed buttons: files/input_script.txt on
    // Android, the file named by NWII_INPUT_SCRIPT elsewhere.
#ifdef __ANDROID__
    const std::string script_path = (internal_dir / "input_script.txt").string();
#else
    const char *script_env = NWII_GETENV("NWII_INPUT_SCRIPT");
    const std::string script_path = script_env ? script_env : "";
#endif
    if (!script_path.empty()) {
      if (auto script = std::make_unique<ScriptSource>(script_path); !script->empty())
        im.add_source(std::move(script));
#ifdef __ANDROID__
      // One run only: a script left behind would drive the user's own
      // launches through the menus.
      std::remove(script_path.c_str());
#endif
    }
  }

  const char *headless_env = NWII_GETENV("NWII_HEADLESS");
  bool headless = headless_env && headless_env[0] == '1';

  SDL_Window* window = nullptr;
  SDL_GLContext gl_ctx = nullptr;
  SDL_AudioDeviceID audio_dev = 0;
  GLuint efb_fbo = 0, efb_tex = 0;
  GLuint xfb_tex = 0;
  GLuint display_copy_tex = 0, display_copy_fbo = 0;


  if (!headless) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0) {
      std::cerr << "SDL_Init failed: " << SDL_GetError() << "\n";
      return 1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
#ifdef __ANDROID__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#endif

    
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    {
      SDL_DisplayMode dm;
      if (SDL_GetCurrentDisplayMode(0, &dm) == 0)
        std::cout << "[GL] display 0: " << dm.w << "x" << dm.h << " fmt="
                  << SDL_GetPixelFormatName(dm.format) << std::endl;
      else
        std::cerr << "[GL] no display mode: " << SDL_GetError()
                  << " (screen locked or no display attached?)" << std::endl;
    }
#ifdef __APPLE__

    
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS,
                        SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#endif
    bool use_gl = (nwii::runtime::Config::get().backend == nwii::runtime::Backend::OpenGL);
    uint32_t window_flags = SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
#ifdef __ANDROID__
    // Immersive full screen: hides Android's status and navigation bars.
    window_flags |= SDL_WINDOW_FULLSCREEN;
#endif
    if (use_gl) {
        window_flags |= SDL_WINDOW_OPENGL;
    } else {
#ifdef SDL_WINDOW_METAL
        window_flags |= SDL_WINDOW_METAL;
#endif
    }
    window = SDL_CreateWindow("NWiiRecomp", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              nwii::runtime::Config::get().window_width,
                              nwii::runtime::Config::get().window_height,
                              window_flags);
    if (!window) {
      std::cerr << "SDL_CreateWindow failed: " << SDL_GetError() << "\n";
      return 1;
    }

    
    extern void GX_SetWindow(void *);
    GX_SetWindow(window);
    if (use_gl) {
      gl_ctx = SDL_GL_CreateContext(window);
      if (!gl_ctx) {
        std::cerr << "SDL_GL_CreateContext failed: " << SDL_GetError() << "\n";
        return 1;
      }
#ifndef __ANDROID__
      if (!gladLoadGLLoader((GLADloadproc)SDL_GL_GetProcAddress)) {
        std::cerr << "glad: failed to load GL functions\n";
        return 1;
      }
#endif
      std::cout << "[GL] " << (const char *)glGetString(GL_RENDERER) << " | "
                << (const char *)glGetString(GL_VERSION) << std::endl;
      SDL_GL_SetSwapInterval(1);
      pin_to_fast_cores("render thread");
    }
    
    glGenFramebuffers(1, &efb_fbo);
    GLC_BINDFB(GL_FRAMEBUFFER, efb_fbo);
    glGenTextures(1, &efb_tex);
    glBindTexture(GL_TEXTURE_2D, efb_tex);
    // The EFB is 640x528 like the console's: games render scratch data below
    // the 480 visible lines (Mii lighting ramps at y=456) and copy it out.
    const int efb_s = nwii::runtime::gx::nwii_efb_scale();
    GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, GL_RGBA, 640 * efb_s, 528 * efb_s, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, efb_tex, 0);
    {

      
      // A texture rather than a renderbuffer: EFB copies of depth (Z24
      // source) read it in a shader, as the depth-of-field effects need.
      GLuint efb_depth_tex = 0;
      glGenTextures(1, &efb_depth_tex);
      glBindTexture(GL_TEXTURE_2D, efb_depth_tex);
      GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 640 * efb_s, 528 * efb_s, 0,
                   GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D,
                             efb_depth_tex, 0);
    }
    {
      
      GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      std::cout << "[GL] EFB FBO status: 0x" << std::hex << st << std::dec
                << (st == GL_FRAMEBUFFER_COMPLETE ? " (complete)" : " (INCOMPLETE!)")
                << std::endl;
    }
    glGenTextures(1, &display_copy_tex);
    glBindTexture(GL_TEXTURE_2D, display_copy_tex);
    GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, GL_RGBA8, 640 * nwii::runtime::gx::nwii_efb_scale(),
                 480 * nwii::runtime::gx::nwii_efb_scale(), 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glGenFramebuffers(1, &display_copy_fbo);
    GLC_BINDFB(GL_FRAMEBUFFER, display_copy_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           display_copy_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
      nwii::runtime::gx::SetDisplayCopyFramebuffer(display_copy_fbo);
    GLC_BINDFB(GL_FRAMEBUFFER, 0);

    glGenTextures(1, &xfb_tex);
    glBindTexture(GL_TEXTURE_2D, xfb_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    nwii::runtime::audio::open();
  }

#ifdef __ANDROID__
  // First run: install the game from a .rvz placed in the app's external
  // folder (sources/) into private storage, then delete the image.
  if (!headless && !std::filesystem::exists(game_path / "sys" / "main.dol")) {
    const char *external = SDL_AndroidGetExternalStoragePath();
    const auto sources = (external ? std::filesystem::path(external) : internal_dir) / "sources";
    if (!nwii::install::run_install_screen(window, sources, internal_dir / "game")) {
      SDL_GL_DeleteContext(gl_ctx);
      SDL_DestroyWindow(window);
      SDL_Quit();
      return 0;
    }
    game_path = internal_dir / "game";
    game_dir = game_path.string();
    nwii::runtime::Config::get().game_dir = game_dir;
  }
#endif

  auto ctx = std::make_unique<nwii::runtime::CPUContext>();
  nwii::runtime::g_mmu = &ctx->mmu;

  nwii::loader::Executable exe;
  if (!exe.load_unpacked_game(game_dir))
    return 1;

  uint32_t arena_lo = 0x80000000;
  
  for (const auto &sec : exe.sections) {
    uint32_t end_addr = sec.address + sec.size;
    if (end_addr > arena_lo)
      arena_lo = end_addr;

    if (sec.is_bss) {
      for (size_t i = 0; i < sec.size; ++i)
        ctx->mmu.write8(sec.address + i, 0);
    }
  }

  for (const auto &sec : exe.sections) {
    if (!sec.is_bss) {
      std::cout << "[Loader] Loading section at 0x" << std::hex << sec.address << " size 0x" << sec.size << std::dec << std::endl;
      for (size_t i = 0; i < sec.size; ++i) {
        if ((sec.address + i) == 0x80003448) {
            std::cout << "[Loader] Found 0x80003448 inside section! val=" << std::hex << (uint32_t)sec.data[i] << std::dec << std::endl;
        }
        ctx->mmu.write8(sec.address + i, sec.data[i]);
      }
    }

    

    
    
    if (sec.is_text) {
      uint32_t start = sec.address;
      if (NWII_GETENV("NWII_INTERP_LOW"))
        start = std::max<uint32_t>(sec.address, 0x80004000);
      uint32_t end = sec.address + sec.size;
      if (end > start)
        nwii::runtime::add_recompiled_range(start, end);
    }
  }

  arena_lo = (arena_lo + 31) & ~31;

  

  {
    uint32_t stack_top = 0;
    uint32_t hi = 0;
    bool have_hi = false;
    for (uint32_t off = 0; off < 0x200; off += 4) {
      uint32_t insn = ctx->mmu.read32(exe.entry_point + off);
      if ((insn & 0xFFFF0000) == 0x3C200000) { 
        hi = (insn & 0xFFFF) << 16;
        have_hi = true;
      } else if (have_hi && (insn & 0xFFFF0000) == 0x60210000) { 
        stack_top = hi | (insn & 0xFFFF);
        break;
      } else if (have_hi && (insn & 0xFFFF0000) == 0x38210000) { 
        stack_top = hi + (int16_t)(insn & 0xFFFF);
        break;
      }
    }
    if (stack_top >= arena_lo && stack_top < 0x81800000) {
      std::cout << "[Loader] crt stack top 0x" << std::hex << stack_top
                << " above section end 0x" << arena_lo
                << ", raising ArenaLo" << std::dec << std::endl;

      arena_lo = (stack_top + 0x100 + 31) & ~31u;
    }
  }

  bool is_gc = nwii::runtime::Config::get().platform ==
               nwii::runtime::Platform::GameCube;

  
  uint32_t arena_hi = 0x81700000;
  auto &vdisc = nwii::runtime::VirtualDisc::get();
  if (vdisc.init(game_dir)) {
    const auto &boot = vdisc.boot_data();
    
    for (size_t i = 0; i < 0x20 && i < boot.size(); ++i)
      ctx->mmu.write8(0x80000000 + (uint32_t)i, boot[i]);

    const auto &fst = vdisc.fst_data();
    uint32_t fst_size = (uint32_t)fst.size();
    uint32_t fst_addr = (0x81800000 - fst_size) & ~63u;
    for (uint32_t i = 0; i < fst_size; ++i)
      ctx->mmu.write8(fst_addr + i, fst[i]);

    ctx->mmu.write32(0x80000038, fst_addr); 
    ctx->mmu.write32(0x8000003C, fst_size); 
    if (fst_addr < 0x81700000)
      arena_hi = fst_addr & ~31u;
    std::cout << "[Loader] FST loaded at 0x" << std::hex << fst_addr
              << " size 0x" << fst_size << std::dec << std::endl;
  }

  // Console type (Dolphin BootManager): Wii retail Hollywood = 0x10000006,
  
  uint32_t console_type = is_gc ? 0x00000003 : 0x10000006;
  uint32_t mem1_size = 24 * 1024 * 1024; 
  uint32_t mem2_size = 64 * 1024 * 1024; 

  ctx->mmu.write32(0x80000020, is_gc ? 0x0D15EA5E : console_type); 
  
  ctx->mmu.write32(0x80000024, mem1_size);
  
  ctx->mmu.write32(0x80000028, mem1_size);
  ctx->mmu.write32(0x8000002C, console_type);
  // Arena bounds, apploader-style (matches Dolphin BS2 emulation):

  

  if (!is_gc) {
    ctx->mmu.write32(0x80000030, arena_lo);
    ctx->mmu.write32(0x80000034, arena_hi);
  }
  if (!vdisc.valid()) {
    
    ctx->mmu.write32(0x80000038, arena_hi);
  }
  if (is_gc) {

    

    uint32_t gc_arena_hi = arena_hi;
    uint32_t fst_base = ctx->mmu.read32(0x80000038);
    if (fst_base >= 0x80000000 && fst_base < 0x81800000)
      gc_arena_hi = fst_base & ~31u;
    std::filesystem::path bi2_path =
        std::filesystem::path(game_dir) / "sys" / "bi2.bin";
    if (std::filesystem::exists(bi2_path)) {
      std::ifstream bi2(bi2_path, std::ios::binary);
      std::vector<char> bi2_data((std::istreambuf_iterator<char>(bi2)),
                                 std::istreambuf_iterator<char>());
      uint32_t bi2_addr = 0x81200000; 
      for (size_t i = 0; i < bi2_data.size(); ++i)
        ctx->mmu.write8(bi2_addr + (uint32_t)i, (uint8_t)bi2_data[i]);
      ctx->mmu.write32(0x800000F4, bi2_addr);
      std::cout << "[Loader] BI2 loaded at 0x" << std::hex << bi2_addr
                << std::dec << std::endl;
    }

    
    
    ctx->mmu.write32(0x80000030, arena_lo);
    ctx->mmu.write32(0x80000034, gc_arena_hi);
    std::cout << "[Loader] GC Arena = 0x" << std::hex << arena_lo << " - 0x"
              << gc_arena_hi << " (" << std::dec
              << (gc_arena_hi - arena_lo) / 1024 << " KiB)" << std::endl;
  }
  
  ctx->mmu.write32(0x800000F0, mem1_size);

  

  
  
  auto poke_global = [&](uint32_t addr, uint32_t val) {
    for (const auto &sec : exe.sections)
      if (!sec.is_bss && addr >= sec.address && addr < sec.address + sec.size)
        return; 
    ctx->mmu.write32(addr, val);
  };

  if (!is_gc) {

    poke_global(0x80003118, mem2_size);
    poke_global(0x8000311C, mem2_size);
    
    poke_global(0x80003124, 0x90000800);
    poke_global(0x80003128, 0x93e00000);
    poke_global(0x80003130, 0x93e00000);
    poke_global(0x80003134, 0x94000000);
    
    poke_global(0x80003158, 0x00000023);

    // IOS version and build date that the system menu leaves for the game
    // (0x3140/0x3144, mirrored at 0x3188/0x318C). Libraries check them: the
    // WiiConnect24 library panics in NWC24Config.c when the version is zero.
    // The IOS number comes from the TMD's system version (offset 0x184).
    uint32_t ios = 36;
    if (std::ifstream tmd{std::filesystem::path(game_dir) / "tmd.bin", std::ios::binary}) {
      unsigned char raw[8]{};
      if (tmd.seekg(0x184) && tmd.read(reinterpret_cast<char *>(raw), sizeof(raw)) &&
          raw[3] == 1 && raw[7] != 0)
        ios = raw[7];
    }
    // Last retail revision of IOS36 (3608); other IOS numbers get a high one.
    const uint32_t ios_revision = ios == 36 ? 0x0E18 : 0xFFFF;
    constexpr uint32_t ios_build_date = 0x00030110;
    poke_global(0x80003140, (ios << 16) | ios_revision);
    poke_global(0x80003144, ios_build_date);
    poke_global(0x80003188, (ios << 16) | ios_revision);
    poke_global(0x8000318C, ios_build_date);
  }

  

  

  {
    const std::string &gid = nwii::runtime::Config::get().game_id;
    char region = gid.size() >= 4 ? gid[3] : 'E';
    
    bool pal = (region == 'P' || region == 'D' || region == 'F' ||
                region == 'I' || region == 'S' || region == 'H' ||
                region == 'U' || region == 'X' || region == 'Y' ||
                region == 'Z');
    poke_global(0x800000CC, pal ? 1u : 0u);
  }

  ctx->gpr[1] = 0x816FFFF0;

  // Low memory 0xF8/0xFC hold the BUS and CPU clocks (Dolphin writes

  
  
  if (is_gc) {
    ctx->mmu.write32(0x800000F8, 162000000); 
    ctx->mmu.write32(0x800000FC, 486000000); 
    ctx->tb_freq = 40500000;                 
  } else {
    ctx->mmu.write32(0x800000F8, 243000000); 
    ctx->mmu.write32(0x800000FC, 729000000); 
    ctx->tb_freq = 60750000;                 
  }

  ctx->tb_start = std::chrono::steady_clock::now();
#if defined(__aarch64__)
  ctx->tb_start_ticks = nwii::runtime::CPUContext::host_ticks();
#endif

  nwii::runtime::init_ipc_client(*ctx);

  // The recompiled game: built into this library (monolithic builds) or
  // libgame.so loaded from the app's files dir / the APK (runtime/game_abi.h).
  {
    char error[1024] = "";
#ifdef __ANDROID__
    const std::string files_dir = internal_dir.string();
#else
    const std::string files_dir;
#endif
    if (!nwii_load_game(files_dir.c_str(), error, sizeof error)) {
      std::cout << "[Game] cannot load the recompiled game: " << error << std::endl;
      SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "NWii", error, nullptr);
      return 1;
    }
  }

  std::thread cpu_thread(cpu_thread_func, ctx.get());
#if defined(_WIN32)
  start_sampler("render");
#endif

  auto next_vblank = std::chrono::steady_clock::now();
  const auto vblank_period = std::chrono::microseconds(
      nwii::runtime::Config::get().game_id.size() >= 4 &&
      nwii::runtime::Config::get().game_id[3] == 'P' ? 20000 : 16667);
  // Retraces come from their own 60 Hz (50 Hz PAL) clock, as on the console.
  // Raised from the render loop they were limited to one per render
  // iteration: with a 50 ms frame to draw the game waited for the next
  // retrace and the two threads ran one after the other. Now the game runs
  // at its own speed and the renderer shows the newest frame.
  // NWII_VBLANK_RENDER=1: old behaviour.
  static const bool vblank_from_render = NWII_GETENV("NWII_VBLANK_RENDER") != nullptr;
  std::thread vblank_thread;
  if (!headless && !vblank_from_render) {
    vblank_thread = std::thread([&ctx, vblank_period] {
      auto next = std::chrono::steady_clock::now() + vblank_period;
      while (ctx->is_running) {
        std::this_thread::sleep_until(next);
        ctx->vblank_pending = true;
        ++g_loop_vblanks;
        next += vblank_period;
        const auto now = std::chrono::steady_clock::now();
        if (now >= next + vblank_period) next = now + vblank_period;
      }
    });
  }
  if (headless) {
    
    uint64_t tick = 0;
    while (ctx->is_running) {
      std::this_thread::sleep_for(std::chrono::milliseconds(16));

      
      nwii::runtime::input::InputManager::get().update();

      extern void ProcessGXFifo();
      ProcessGXFifo();
      ctx->vblank_pending = true;
      if (NWII_GETENV("NWII_SAMPLE") && (++tick % 60) == 0) {
        std::cout << "[Sample] pc=0x" << std::hex << ctx->pc << " lr=0x"
                  << ctx->lr << " msr=0x" << ctx->msr << " r3=0x" << ctx->gpr[3]
                  << " cb=" << (ctx->in_callback ? 1 : 0) << " inst=" << std::dec
                  << ctx->inst_count << "\n";
        
        if (const char *env = NWII_GETENV("NWII_PEEK")) {
          uint32_t pa = 0, pw = 8;
          if (std::sscanf(env, "%x,%u", &pa, &pw) >= 1 && pa) {
            std::cout << "[Peek] " << std::hex << pa << ":";
            for (uint32_t i = 0; i < pw && i < 32; i++)
              std::cout << " " << ctx->mmu.read32(pa + i * 4);
            std::cout << std::dec << "\n";
          }
        }

        
        if ((tick % 300) == 0 && ctx->gpr[13] >= 0x80000000u) {
          uint32_t r13 = ctx->gpr[13];
          std::cout << "  [RunQ] bitmap=0x" << std::hex
                    << ctx->mmu.read32(r13 - 0x21c8) << " resched=0x"
                    << ctx->mmu.read32(r13 - 0x21c4) << " cur=0x"
                    << ctx->mmu.read32(0x800000E4)

                    << " retrace=" << std::dec << ctx->mmu.read32(r13 - 0x2358)
                    << std::hex << " postCB=0x" << ctx->mmu.read32(r13 - 0x2344)
                    << std::dec << "\n";

          
          uint32_t vs = ctx->mmu.read32(r13 - 0x29c0);

          
          uint32_t ef = ctx->mmu.read32(r13 - 0x2AF0);
          std::cout << "  [FlipG] vs=0x" << std::hex << vs
                    << " vsA2=" << std::dec << (int)ctx->mmu.read8(vs + 0xa2)
                    << " pend29b6=" << (int)ctx->mmu.read8(r13 - 0x29b6)
                    << " b29b5=" << (int)ctx->mmu.read8(r13 - 0x29b5)
                    << " b4808=" << (int)ctx->mmu.read8(r13 - 0x4808)
                    << " ef=0x" << std::hex << ef
                    << " efB0=0x" << (ef ? ctx->mmu.read32(ef + 0xb0) : 0)
                    << " efB4=0x" << (ef ? ctx->mmu.read32(ef + 0xb4) : 0)
                    << " efB8=" << std::dec << (ef ? (int)ctx->mmu.read8(ef + 0xb8) : -1)
                    << " efBE=" << (ef ? (int)ctx->mmu.read8(ef + 0xbe) : -1)
                    << " ef9C=" << (ef ? (int)ctx->mmu.read32(ef + 0x9c) : -1)
                    << " ddflag=" << (int)ctx->mmu.read8(r13 - 0x2368)
                    << std::hex << " tok=0x" << ctx->mmu.read16(r13 - 0x29b8)
                    << " pe_sr=0x" << nwii::runtime::hw::g_pe_sr
                    << std::dec << "\n";

          
          std::cout << "  [VIwrap] hwp=0x" << std::hex
                    << ctx->mmu.read32(r13 - 0x4118) << " shp=0x"
                    << ctx->mmu.read32(r13 - 0x239c) << " sdkPre=0x"
                    << ctx->mmu.read32(r13 - 0x2348) << " wrapPre=0x"
                    << ctx->mmu.read32(r13 - 0x237c) << std::dec << "\n";
        }

        
        
        if ((tick % 300) == 0) {
          uint32_t cur = ctx->mmu.read32(0x800000E4);
          uint32_t th = ctx->mmu.read32(0x800000DC);
          int guard = 0;
          while (th >= 0x80000000u && th < 0x81800000u && guard++ < 16) {
          uint32_t q = 0x803540e0;
          std::cout << "Queue " << std::hex << q << ": msgArray=" << ctx->mmu.read32(q+16) << " count=" << ctx->mmu.read32(q+20) << " first=" << ctx->mmu.read32(q+24) << " used=" << ctx->mmu.read32(q+28) << "\n";

            uint16_t state = ctx->mmu.read16(th + 0x2C8);
            uint32_t prio = ctx->mmu.read32(th + 0x2D0);
            uint32_t wq = ctx->mmu.read32(th + 0x2DC);
            uint32_t srr0 = ctx->mmu.read32(th + 0x198);
            std::cout << "  [Thr] 0x" << std::hex << th << (th == cur ? "*" : " ")
                      << " st=" << std::dec << state << " pr=" << prio
                      << " wq=0x" << std::hex << wq << " srr0=0x" << srr0;
            if (wq >= 0x80000000u && wq < 0x81800000u) {
              std::cout << " wq[-2..5]:";
              for (int i = -2; i < 6; ++i)
                std::cout << " " << ctx->mmu.read32(wq + i * 4);
            }
            std::cout << std::dec << "\n";
            th = ctx->mmu.read32(th + 0x2FC);
          }
        }
      }
    }
  } else {
    
    std::vector<unsigned char> xfb_px;
    unsigned xfb_w = 0, xfb_h = 0;
    bool quit = false;

    while (!quit && ctx->is_running) {
      if (!headless) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
          if (e.type == SDL_QUIT) quit = true;
        }
      }

      nwii::runtime::input::InputManager::get().update();

      if (!headless) {
        GLC_BINDFB(GL_FRAMEBUFFER, efb_fbo);
        glViewport(0, 0, 640 * nwii::runtime::gx::nwii_efb_scale(),
                   528 * nwii::runtime::gx::nwii_efb_scale());
      }

      extern void GX_GetXfb(uint32_t*, unsigned*, unsigned*, unsigned*);
      uint32_t xfb_addr; unsigned xw, xh, xstride;
      GX_GetXfb(&xfb_addr, &xw, &xh, &xstride);
      if (nwii::runtime::hw::g_vi_top_field_base != 0) {
        xfb_addr = nwii::runtime::hw::g_vi_top_field_base;
      }

      if (xfb_addr && xw && xh && xw <= 720 && xh <= 576 && NWII_GETENV("NWII_XFB") && !headless) {
        xfb_px.resize((size_t)xw * xh * 4);
        auto clamp8 = [](float v) -> unsigned char { return (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v); };
        for (unsigned y = 0; y < xh; ++y) {
          uint32_t row = (xfb_addr | 0x80000000u) + (uint32_t)y * xstride;
          for (unsigned x = 0; x < xw; x += 2) {
            uint8_t y0 = ctx->mmu.read8(row + x * 2 + 0);
            uint8_t cb = ctx->mmu.read8(row + x * 2 + 1);
            uint8_t y1 = ctx->mmu.read8(row + x * 2 + 2);
            uint8_t cr = ctx->mmu.read8(row + x * 2 + 3);
            float fcb = (float)cb - 128.0f, fcr = (float)cr - 128.0f;
            for (int k = 0; k < 2; ++k) {
              float yy = (float)(k ? y1 : y0);
              size_t p = ((size_t)y * xw + x + k) * 4;
              if (x + (unsigned)k >= xw) break;
              xfb_px[p + 0] = clamp8(yy + 1.371f * fcr);
              xfb_px[p + 1] = clamp8(yy - 0.336f * fcb - 0.698f * fcr);
              xfb_px[p + 2] = clamp8(yy + 1.732f * fcb);
              xfb_px[p + 3] = 255;
            }
          }
        }
        glBindTexture(GL_TEXTURE_2D, xfb_tex);
        if (xw != xfb_w || xh != xfb_h) {
          GLC_TEX_IMAGE_2D(GL_TEXTURE_2D, 0, GL_RGBA, xw, xh, 0, GL_RGBA, GL_UNSIGNED_BYTE, xfb_px.data());
          xfb_w = xw; xfb_h = xh;
        } else {
          GLC_TEX_SUB_IMAGE_2D(GL_TEXTURE_2D, 0, 0, 0, xw, xh, GL_RGBA, GL_UNSIGNED_BYTE, xfb_px.data());
        }
      }

      extern void ProcessGXFifo();
      {
        const auto f0 = std::chrono::steady_clock::now();
        timespec c0{}, c1{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
        ProcessGXFifo();
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
        // CPU time this thread actually ran in the FIFO (the rest of
        // fifo_ms is waiting: for the game thread, the driver, the GPU).
        g_loop_fifo_cpu_us += uint64_t((c1.tv_sec - c0.tv_sec) * 1000000ll +
                                       (c1.tv_nsec - c0.tv_nsec) / 1000);
        g_loop_fifo_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - f0).count());
      }

      

      if (!headless) {
        static auto t0 = std::chrono::steady_clock::now();
        static int stat_n = 0;
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - t0).count() >=
            5) {
          t0 = now;
          extern uint64_t g_stat_frames, g_stat_draws;
          extern uint64_t g_stat_parse_us, g_stat_render_us;
          extern uint64_t nwii_stat_hash0(), nwii_stat_shaders();
          std::vector<unsigned char> p(640 * 480 * 4);
          GLC_BINDFB(GL_READ_FRAMEBUFFER, efb_fbo);
          glReadPixels(0, 48, 640, 480, GL_RGBA, GL_UNSIGNED_BYTE, p.data());
          GLC_BINDFB(GL_READ_FRAMEBUFFER, 0);
          size_t nonblack = 0;
          for (size_t i = 0; i < p.size(); i += 4)
            if (p[i] | p[i + 1] | p[i + 2])
              ++nonblack;
          std::cout << "[CPU] pc=0x" << std::hex << ctx->pc << " lr=0x" << ctx->lr
                    << " ctr=0x" << ctx->ctr << " r3=0x" << ctx->gpr[3] << " r4=0x"
                    << ctx->gpr[4] << " msr=0x" << ctx->msr << " cb=" << ctx->in_callback
                    << " depth=" << std::dec << ctx->callback_depth << " saved=0x"
                    << std::hex << ctx->dispatch_saved_ctx << " inst=" << std::dec
                    << ctx->inst_count << " resched=" << ctx->mmu.read32(ctx->gpr[13] - 25320)
                    << " runbits=0x" << std::hex << ctx->mmu.read32(ctx->gpr[13] - 25312)
                    << " hint=" << ctx->mmu.read32(ctx->gpr[13] - 25316) << std::dec
                    << " f0..f4=" << ctx->fpr[0] << "," << ctx->fpr[1] << "," << ctx->fpr[2] << ","
                    << ctx->fpr[3] << "," << ctx->fpr[4] << " f31=" << ctx->fpr[31] << std::endl;
          {
            using nwii::runtime::g_ppc_calls;
            using nwii::runtime::g_advance_calls;
            static uint64_t lp = 0, la = 0;
            std::cout << "[SCHED] checks/s=" << (g_ppc_calls - lp) / 5 << " advance/s="
                      << (g_advance_calls - la) / 5 << std::endl;
            lp = g_ppc_calls; la = g_advance_calls;
          }
          {
            // When no frame was drawn in the last interval, list the game's
            // threads (OS active-thread queue) with where each one waits:
            // saved PC/LR and the caller chain from the saved stack pointer.
            static uint64_t last_frames = ~0ull;
            static int dumps = 0;
            if (g_stat_frames == last_frames && dumps < 3) {
              ++dumps;
              auto& m = ctx->mmu;
              uint32_t t = m.read32(0x800000DC);
              const uint32_t current = m.read32(0x800000E4);
              {
                // Decrementer and OS alarm queue (head at r13-25440 in this
                // build): a sleeping thread waits for one of these to fire.
                const uint64_t tb = ctx->read_timebase();
                std::cout << "[ALARM] tb=0x" << std::hex << tb << " dec_pending="
                          << ctx->dec_irq_pending << " dec_value=0x" << ctx->dec_value
                          << " since_write=0x" << (tb - ctx->dec_written_tb) << " msr=0x"
                          << ctx->msr << " in_cb=" << ctx->in_callback << " saved=0x"
                          << ctx->dispatch_saved_ctx << std::endl;
                uint32_t a = m.read32(ctx->gpr[13] - 25440);
                for (int n = 0; a >= 0x80000000u && a < 0x94000000u && n < 16; ++n) {
                  const uint64_t fire = (uint64_t(m.read32(a + 8)) << 32) | m.read32(a + 12);
                  std::cout << "[ALARM]  0x" << a << " handler=0x" << m.read32(a)
                            << " fire=0x" << fire << " in=" << std::dec
                            << int64_t(fire - tb) << std::hex << " period=0x"
                            << m.read32(a + 0x1C) << std::endl;
                  a = m.read32(a + 0x14);
                }
                std::cout << std::dec;
              }
              for (int n = 0; t >= 0x80000000u && t < 0x94000000u && n < 24; ++n) {
                std::cout << "[THREAD] 0x" << std::hex << t << (t == current ? "*" : "")
                          << " state=" << m.read16(t + 0x2C8) << " prio=" << std::dec
                          << m.read32(t + 0x2D0) << " suspend=" << m.read32(t + 0x2CC)
                          << std::hex << " queue=0x" << m.read32(t + 0x2DC)
                          << " mutex=0x" << m.read32(t + 0x2F0) << " pc=0x" << m.read32(t + 0x198)
                          << " lr=0x" << m.read32(t + 0x84) << " stack:";
                uint32_t sp = m.read32(t + 4);
                for (int d = 0; d < 10 && sp >= 0x80000000u && sp < 0x94000000u; ++d) {
                  sp = m.read32(sp);
                  if (sp < 0x80000000u || sp >= 0x94000000u) break;
                  std::cout << " 0x" << m.read32(sp + 4);
                }
                std::cout << std::dec << std::endl;
                t = m.read32(t + 0x2FC);
              }
            }
            last_frames = g_stat_frames;
          }
          // Android resets thread affinity when the app changes cpuset
          // (e.g. coming to the foreground), which left the render thread
          // free to land on the little cores or share the game thread's.
          pin_to_fast_cores("render thread", true);
          if (g_game_tid)
            pin_to_fast_cores("game thread", true, g_game_tid);
          extern int g_gx_worker_tid;
          if (g_gx_worker_tid)
            pin_to_fast_cores("gx worker", true, g_gx_worker_tid);
#if defined(__clang__) || defined(__GNUC__)
          // Builds with -fprofile-generate (PGO): the app is force-stopped
          // and never runs its exit handlers, so write the profile every
          // minute after the first two.
          static int pgo_ticks = 0;
          if (__llvm_profile_write_file && ++pgo_ticks >= 24 && pgo_ticks % 12 == 0)
            std::cout << "[PGO] profile written: " << __llvm_profile_write_file() << std::endl;
#endif
          extern uint64_t g_stat_xfb_copies;
          extern uint64_t g_render_us, g_render_cpu_us;
          static uint64_t last_xfb = 0;
          std::cout << "[LOOP] xfb_copies/s=" << (g_stat_xfb_copies - last_xfb) / 5
                    << " iters/s=" << g_loop_iters / 5 << " vblanks/s=" << g_loop_vblanks / 5
                    << " swap_ms/s=" << g_loop_swap_us / 5000 << " fifo_ms/s=" << g_loop_fifo_us / 5000
                    << " fifo_cpu_ms/s=" << g_loop_fifo_cpu_us / 5000
                    << " render_ms/s=" << g_render_us / 5000
                    << " render_cpu_ms/s=" << g_render_cpu_us / 5000 << std::endl;
          g_render_us = g_render_cpu_us = 0;
          g_loop_iters = g_loop_vblanks = g_loop_swap_us = g_loop_fifo_us = g_loop_fifo_cpu_us = 0;
          last_xfb = g_stat_xfb_copies;
          std::cout << "[AUDIO] " << nwii::runtime::audio::stats() << std::endl;
          {
            static int heap_ticks = 0;
            if (++heap_ticks % 2 == 0) HeapSampleDump();
          }
          std::cout << "[STAT] " << ++stat_n * 5 << "s frames=" << std::dec
                    << g_stat_frames << " draws=" << g_stat_draws
                    << " parse_ms=" << g_stat_parse_us / 1000
                    << " render_ms=" << g_stat_render_us / 1000
                    << " efb_nonblack=" << nonblack << "/307200"
                    << " shaders=" << nwii_stat_shaders() << " hash0=0x"
                    << std::hex << nwii_stat_hash0();
          g_stat_parse_us = 0;
          g_stat_render_us = 0;

          std::cout << " E0..E7=";
          for (int i = 0xE0; i <= 0xE7; ++i)
            std::cout << nwii::runtime::gx::g_state.bp[i] << ",";

          
          std::cout << std::dec << " projType="
                    << nwii::runtime::gx::g_state.projType
                    << " projSet=" << (int)nwii::runtime::gx::g_state.projSet
                    << " proj=";
          for (int i = 0; i < 6; ++i)
            std::cout << nwii::runtime::gx::g_state.projection[i] << ",";

          
          uint32_t base = nwii::runtime::gx::g_state.texStages[0].base_addr;
          uint32_t toff = nwii::runtime::gx::g_state.texStages[0].tlut_offset;
          uint32_t tex_nz = 0, tlut_nz = 0;
          if (nwii::runtime::g_ctx_ptr) {
            for (uint32_t i = 0; i < 2048; ++i)
              if (nwii::runtime::g_ctx_ptr->mmu.read8(base + i))
                ++tex_nz;
          }
          for (uint32_t i = 0; i < 512; ++i) {
            uint32_t idx = toff + i;
            if (idx < sizeof(nwii::runtime::gx::g_state.tlutMem) &&
                nwii::runtime::gx::g_state.tlutMem[idx])
              ++tlut_nz;
          }
          std::cout << " tex0=" << std::hex << base << std::dec << "/"
                    << nwii::runtime::gx::g_state.texStages[0].width << "x"
                    << nwii::runtime::gx::g_state.texStages[0].height << "/f"
                    << (int)nwii::runtime::gx::g_state.texStages[0].format
                    << " texnz=" << tex_nz << "/2048 tlutnz=" << tlut_nz << "/512"
                    << std::endl;
        }
      }

      if (!headless) {
        GLC_BINDFB(GL_FRAMEBUFFER, 0);
        int draw_w = 0, draw_h = 0;
        SDL_GL_GetDrawableSize(window, &draw_w, &draw_h);
#ifdef __ANDROID__
        {
          // Huawei APS (game resolution scaling) can resize the EGL surface
          // under the window; present to the surface's real size.
          using QuerySurface = unsigned (*)(void *, void *, int, int *);
          using GetCurrent = void *(*)();
          using GetSurface = void *(*)(int);
          static QuerySurface query = nullptr;
          static GetCurrent get_display = nullptr;
          static GetSurface get_surface = nullptr;
          static bool looked_up = false;
          if (!looked_up) {
            looked_up = true;
            if (void *egl = dlopen("libEGL.so", RTLD_NOW)) {
              query = reinterpret_cast<QuerySurface>(dlsym(egl, "eglQuerySurface"));
              get_display = reinterpret_cast<GetCurrent>(dlsym(egl, "eglGetCurrentDisplay"));
              get_surface = reinterpret_cast<GetSurface>(dlsym(egl, "eglGetCurrentSurface"));
            }
          }
          int egl_w = 0, egl_h = 0;
          if (query && get_display && get_surface) {
            void *dpy = get_display();
            void *surf = get_surface(0x3059 /* EGL_DRAW */);
            query(dpy, surf, 0x3057 /* EGL_WIDTH */, &egl_w);
            query(dpy, surf, 0x3056 /* EGL_HEIGHT */, &egl_h);
          }
          static int last_w = -1, last_h = -1, last_ew = -1, last_eh = -1;
          if (draw_w != last_w || draw_h != last_h || egl_w != last_ew || egl_h != last_eh) {
            int win_w = 0, win_h = 0;
            SDL_GetWindowSize(window, &win_w, &win_h);
            SDL_Log("[Present] drawable %dx%d window %dx%d egl %dx%d", draw_w, draw_h,
                    win_w, win_h, egl_w, egl_h);
            last_w = draw_w; last_h = draw_h; last_ew = egl_w; last_eh = egl_h;
          }
          if (egl_w > 0 && egl_h > 0) {
            draw_w = egl_w;
            draw_h = egl_h;
          }
        }
#endif
        glViewport(0, 0, draw_w, draw_h);
        glClearColor(0, 0, 0, 1);
        // The renderer leaves the game's colour/alpha write mask set.
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        GLC_CLEAR(GL_COLOR_BUFFER_BIT);

        GLuint present_fbo = efb_fbo;
        if (const GLuint copied = nwii::runtime::gx::GetDisplayCopyFramebuffer())
          present_fbo = copied;
        GLC_BINDFB(GL_READ_FRAMEBUFFER, present_fbo);
        GLC_BINDFB(GL_DRAW_FRAMEBUFFER, 0);
        const int efb_s = nwii::runtime::gx::nwii_efb_scale();
        const GLint present_y0 = present_fbo == efb_fbo ? 48 : 0; // EFB is 528 tall
        GLC_BLITFB(0, present_y0 * efb_s, 640 * efb_s, (present_y0 + 480) * efb_s, 0, 0,
                          draw_w, draw_h,
                          GL_COLOR_BUFFER_BIT, GL_LINEAR);

        if (const char *shot_pfx = NWII_GETENV("NWII_SCREENSHOT")) {
          static int shot_frame = 0;
          if ((++shot_frame % 300) == 0) {
            std::vector<unsigned char> px(640 * 480 * 4);
            // What the display shows: the XFB copy, or the EFB before one.
            GLC_BINDFB(GL_READ_FRAMEBUFFER, present_fbo);
            glReadPixels(0, present_y0, 640, 480, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            std::vector<unsigned char> flip(px.size());
            for (int y = 0; y < 480; ++y)
              std::memcpy(&flip[(size_t)y * 640 * 4],
                          &px[(size_t)(479 - y) * 640 * 4], 640 * 4);
            SDL_Surface *s = SDL_CreateRGBSurfaceFrom(
                flip.data(), 640, 480, 32, 640 * 4, 0x000000FF, 0x0000FF00,
                0x00FF0000, 0xFF000000);
            if (s) {
              std::string p = std::string(shot_pfx) + "_" +
                              std::to_string(shot_frame) + ".bmp";
              SDL_SaveBMP(s, p.c_str());
              SDL_FreeSurface(s);
            }
            GLC_BINDFB(GL_READ_FRAMEBUFFER, 0);
          }
        }

        const auto swap0 = std::chrono::steady_clock::now();
        // At most one frame queued on the GPU. Vertices are streamed with
        // glBufferData, so the driver keeps every batch's copy until the GPU
        // has drawn that frame; when the Mali-G51 fell behind (~300k vertices
        // a frame in the race intro) the queued copies grew by hundreds of MB
        // in seconds and the low-memory killer closed the app (1.8 GB of RAM
        // in all). Wait for the previous frame before queuing this one.
        // NWII_GPU_QUEUE=0 disables the wait.
        static const bool s_gpu_wait = [] {
          const char *e = NWII_GETENV("NWII_GPU_QUEUE");
          return !(e && e[0] == '0');
        }();
        static GLsync s_prev_frame = nullptr;
        if (s_gpu_wait && s_prev_frame) {
          glClientWaitSync(s_prev_frame, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000ull);
          glDeleteSync(s_prev_frame);
          s_prev_frame = nullptr;
        }
        SDL_GL_SwapWindow(window);
        if (s_gpu_wait)
          s_prev_frame = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        g_loop_swap_us += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - swap0).count());
      }
      ++g_loop_iters;

      // A render iteration can finish without a buffer swap during boot.
      // The next retrace is scheduled on the fixed 60 Hz grid, not one
      // period after "now": the loop is paced by the swap (vsync, also
      // ~16.7 ms), and rescheduling from "now" put each deadline just after
      // the following iteration, so every other retrace was skipped and the
      // game saw 30 Hz. Far behind (a stall), the grid restarts from now.
      const auto now = std::chrono::steady_clock::now();
      if (vblank_from_render && now >= next_vblank) {
        ctx->vblank_pending = true;
        ++g_loop_vblanks;
        next_vblank += vblank_period;
        if (now >= next_vblank + vblank_period)
          next_vblank = now + vblank_period;
      }
    }

    if (!headless) {
      nwii::runtime::audio::close();
      nwii::runtime::gx::SetDisplayCopyFramebuffer(0);
      glDeleteFramebuffers(1, &display_copy_fbo);
      glDeleteTextures(1, &display_copy_tex);
      SDL_GL_DeleteContext(gl_ctx);
      SDL_DestroyWindow(window);
      nwii::runtime::input::InputManager::get().clear_sources();
      SDL_Quit();
    }
  }

  ctx->is_running = false;
  ctx->pc = 0; 
  if (vblank_thread.joinable())
    vblank_thread.join();
  if (cpu_thread.joinable())
    cpu_thread.join();

  nwii::runtime::shutdown();
  return 0;
}