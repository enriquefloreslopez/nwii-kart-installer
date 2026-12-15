// The runtime side of runtime/game_abi.h: finds the recompiled game.
#include "runtime/game_abi.h"

#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef NWII_GAME_DLOPEN
#include <dlfcn.h>
#include <sys/stat.h>
#else
extern "C" const NwiiGameApi *nwii_game_api_v1(void);
#endif

namespace {
const NwiiGameApi *g_game = nullptr;

void set_error(char *error, unsigned size, const std::string &text) {
  if (error && size) std::snprintf(error, size, "%s", text.c_str());
}

const NwiiGameApi *check(const NwiiGameApi *api, const std::string &where, char *error,
                         unsigned size) {
  if (!api) {
    set_error(error, size, where + ": entry returned no table");
    return nullptr;
  }
  if (api->abi_version != NWII_GAME_ABI_VERSION || api->size < sizeof(NwiiGameApi) ||
      !api->run_game) {
    set_error(error, size,
              where + ": game ABI " + std::to_string(api->abi_version) + " (size " +
                  std::to_string(api->size) + "), runtime needs " +
                  std::to_string(NWII_GAME_ABI_VERSION) + "; rebuild the game");
    return nullptr;
  }
  return api;
}

#ifdef NWII_GAME_DLOPEN
const NwiiGameApi *open_game(const std::string &path, char *error, unsigned size) {
  // RTLD_NOW: report missing runtime symbols here, not in the middle of a
  // race. RTLD_LOCAL: nothing else links against the game.
  void *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) {
    const char *why = dlerror();
    set_error(error, size, path + ": " + (why ? why : "dlopen failed"));
    return nullptr;
  }
  auto entry = reinterpret_cast<NwiiGameEntry>(dlsym(handle, NWII_GAME_ENTRY));
  if (!entry) {
    set_error(error, size, path + ": no " NWII_GAME_ENTRY);
    dlclose(handle);
    return nullptr;
  }
  const NwiiGameApi *api = check(entry(), path, error, size);
  if (!api) dlclose(handle);
  return api;
}

bool exists(const std::string &path) {
  struct stat st;
  return stat(path.c_str(), &st) == 0;
}
#endif
} // namespace

extern "C" uint32_t nwii_runtime_abi_version(void) { return NWII_GAME_ABI_VERSION; }

extern "C" const NwiiGameApi *nwii_game(void) { return g_game; }

extern "C" const NwiiGameApi *nwii_load_game(const char *files_dir, char *error,
                                             unsigned error_size) {
  if (g_game) return g_game;
#ifdef NWII_GAME_DLOPEN
  // 1. NWII_GAME_LIB (files/env on Android, the environment on PC).
  // 2. <files_dir>/libgame.so: what the on-device installer writes.
  // 3. libgame.so by name: the APK's native library dir (development builds
  //    package it next to libnwiiruntime.so).
  std::string tried;
  std::string candidates[3];
  int count = 0;
  if (const char *env = std::getenv("NWII_GAME_LIB"); env && *env) candidates[count++] = env;
  if (files_dir && *files_dir) {
    const std::string installed = std::string(files_dir) + "/" NWII_GAME_LIBRARY;
    if (exists(installed)) candidates[count++] = installed;
  }
  candidates[count++] = NWII_GAME_LIBRARY;
  for (int i = 0; i < count; ++i) {
    char why[512] = "";
    if (const NwiiGameApi *api = open_game(candidates[i], why, sizeof why)) {
      std::printf("[Game] loaded %s (ABI %u%s%s)\n", candidates[i].c_str(), api->abi_version,
                  api->game_id ? ", " : "", api->game_id ? api->game_id : "");
      g_game = api;
      return g_game;
    }
    tried += (tried.empty() ? "" : "; ") + std::string(why);
  }
  set_error(error, error_size, tried);
  return nullptr;
#else
  (void)files_dir;
  g_game = check(nwii_game_api_v1(), "built-in game", error, error_size);
  return g_game;
#endif
}
