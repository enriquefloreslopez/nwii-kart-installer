// The game side of runtime/game_abi.h: the one symbol libgame.so exports.
// Compiled into libgame.so in split builds (NWII_SPLIT_GAME) and into the
// runtime's static library in monolithic ones, where game_loader.cpp calls it
// directly.
#include "runtime/game_abi.h"

extern "C" void run_game(nwii::runtime::CPUContext &ctx);
#if (defined(__clang__) || defined(__GNUC__)) && !defined(_MSC_VER)
#define NWII_HAVE_WEAK 1
extern "C" __attribute__((weak)) void func_8012B790(nwii::runtime::CPUContext &ctx);
#endif

namespace {
void run_game_entry(NwiiCpuContext *ctx) { run_game(*ctx); }
#ifdef NWII_HAVE_WEAK
void axfx_reverb_entry(NwiiCpuContext *ctx) { func_8012B790(*ctx); }
#endif
} // namespace

#if defined(_WIN32)
#define NWII_GAME_EXPORT
#else
#define NWII_GAME_EXPORT __attribute__((visibility("default")))
#endif

extern "C" NWII_GAME_EXPORT const NwiiGameApi *nwii_game_api_v1(void) {
  static const NwiiGameApi api = {
      NWII_GAME_ABI_VERSION,
      sizeof(NwiiGameApi),
#ifdef NWII_GAME_ID
      NWII_GAME_ID,
#else
      nullptr,
#endif
      run_game_entry,
#ifdef NWII_HAVE_WEAK
      func_8012B790 ? axfx_reverb_entry : nullptr,
#else
      nullptr,
#endif
  };
  return &api;
}
