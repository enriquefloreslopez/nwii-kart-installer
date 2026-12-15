/* Boundary between the public runtime (libnwiiruntime.so, prebuilt into the
 * APK) and the recompiled game code (libgame.so, compiled from the user's own
 * disc, on the device or on a PC).
 *
 * Game -> runtime: the generated code calls the runtime's helpers directly
 * (HLE natives, MMIO slow paths, GX write-gather pipe, callbacks, ...). They
 * are resolved by the dynamic linker against libnwiiruntime.so, which exports
 * exactly the names in src/game_abi/runtime_exports.map; anything else the
 * game needs fails the link of libgame.so (-Wl,--no-undefined), not at run
 * time. Rule for the headers the generated code includes (cpu_context.h,
 * config.h, ...): no inline functions or inline variables holding shared
 * state (function-local statics, `inline` globals). The game gets its own
 * copy of those; put the state in a runtime .cpp (see Config::get).
 *
 * Runtime -> game: one C entry point, NWII_GAME_ENTRY, returning the table
 * below. The runtime checks abi_version and size before using it.
 *
 * Bump NWII_GAME_ABI_VERSION whenever the table, CPUContext's layout or the
 * exported runtime functions change in an incompatible way: a game library
 * built against another version is rejected (the installer rebuilds it). */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
namespace nwii::runtime { struct CPUContext; }
typedef nwii::runtime::CPUContext NwiiCpuContext;
extern "C" {
#else
typedef struct NwiiCpuContext NwiiCpuContext;
#endif

#define NWII_GAME_ABI_VERSION 1u
#define NWII_GAME_ENTRY "nwii_game_api_v1"
/* File name of the game library: in the app's files dir (installer output)
 * or, for development builds, packaged in the APK's native library dir. */
#define NWII_GAME_LIBRARY "libgame.so"

typedef void (*NwiiGameFunction)(NwiiCpuContext *ctx);

typedef struct NwiiGameApi {
  uint32_t abi_version; /* NWII_GAME_ABI_VERSION the game was built with */
  uint32_t size;        /* sizeof(NwiiGameApi) of that build */
  const char *game_id;  /* e.g. "RMCE01" (may be NULL) */
  /* Runs the guest from ctx->pc until it stops (the game thread's body). */
  NwiiGameFunction run_game;
  /* Optional recompiled functions the runtime calls by address (debug
   * checks); NULL when the game does not have them. */
  NwiiGameFunction axfx_reverb_8012B790;
} NwiiGameApi;

typedef const NwiiGameApi *(*NwiiGameEntry)(void);

/* Runtime side (game_loader.cpp). */
/* Loads the game library: `path` when given, else $NWII_GAME_LIB, else
 * <files_dir>/libgame.so, else libgame.so from the APK. In a monolithic build
 * (game linked into the same library) it just returns the built-in table.
 * On failure returns NULL and writes a message to `error` (may be NULL). */
const NwiiGameApi *nwii_load_game(const char *files_dir, char *error, unsigned error_size);
/* The table nwii_load_game returned (NULL before / on failure). */
const NwiiGameApi *nwii_game(void);
uint32_t nwii_runtime_abi_version(void);

#ifdef __cplusplus
}
#endif
