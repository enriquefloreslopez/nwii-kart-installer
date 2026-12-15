/* On-device build driver (installer phase 4): compiles the recompiled game
 * (an nWiiRecomp export, recipe nwii_build.txt) into libgame.so with the
 * clang/lld shipped in the APK, and checks that the result loads.
 *
 * The toolchain executables live in the APK's native library dir as
 * libnwtc_clang.so / libnwtc_lld.so (Android 10+ only allows exec from there
 * for targetSdk >= 29), their Termux shared libraries as libnwtc_*.so, and the
 * sysroot/resource dir/link inputs as APK assets under assets/nwii-tc/.
 * nwii_tc_install() unpacks those assets into <files>/toolchain once (keyed by
 * VERSION) and recreates the libraries' sonames as symlinks there.
 *
 * Everything runs in child processes (posix_spawn); the caller's thread blocks
 * in nwii_build_game() and gets one progress callback per event. The caller
 * should hold a wake lock / foreground service: a build takes ~1-2 h on a
 * Kirin 710.
 *
 * Safety (the 1.7 GB test tablet rebooted from OOM with 4 compiles):
 *   - at most 2 jobs; 1 by default, 2 only while MemAvailable > 1.5 GB;
 *   - no new job while MemAvailable < min_mem_mb (default 400); with 2 jobs
 *     running the newest is killed and requeued; a single job is killed and the
 *     build aborts (resumable) if MemAvailable stays below the limit while swap
 *     is nearly exhausted, or falls below half the limit;
 *   - all jobs are SIGSTOPped above max_temp_c (default 85 C) and resumed 10 C
 *     lower;
 *   - each object is kept with a hash of (toolchain, flags, source,
 *     functions.h): an interrupted build resumes where it stopped.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum NwiiBuildEvent {
  NWII_BUILD_START = 0,   /* a compile started */
  NWII_BUILD_DONE,        /* a compile finished */
  NWII_BUILD_SKIPPED,     /* object up to date (resume) */
  NWII_BUILD_REQUEUED,    /* killed for memory, will run again */
  NWII_BUILD_PAUSED,      /* waiting: memory or temperature */
  NWII_BUILD_FAILED,      /* compile error (see log) */
  NWII_BUILD_LINK,        /* linking started / finished (index = 0 / 1) */
  NWII_BUILD_STATUS       /* periodic sample (every ~10 s) */
};

typedef struct NwiiBuildProgress {
  int event;              /* NwiiBuildEvent */
  int index, total;       /* TU index (0-based) and count */
  const char *name;       /* source (relative to the export) or a message */
  double seconds;         /* wall time of that compile (DONE) */
  uint32_t peak_kb;       /* peak RSS+swap of that compile (DONE) */
  uint32_t mem_avail_kb;  /* MemAvailable now */
  uint32_t swap_free_kb;  /* SwapFree now */
  int temp_c;             /* hottest thermal zone now (-1: unknown) */
  int running;            /* jobs running */
  int done;               /* objects ready (built or skipped) */
} NwiiBuildProgress;

typedef void (*NwiiBuildCallback)(const NwiiBuildProgress *p, void *user);

typedef struct NwiiBuildConfig {
  const char *toolchain_dir;  /* <files>/toolchain (nwii_tc_install) */
  const char *native_lib_dir; /* ApplicationInfo.nativeLibraryDir */
  const char *export_dir;     /* the postprocessed export (nwii_build.txt) */
  const char *obj_dir;        /* objects + logs (created) */
  const char *output;         /* e.g. <files>/libgame.so; NULL: no link */
  const char *opt;            /* "-O2" (default) / "-O1" ... */
  const char *profile;        /* .profdata for -fprofile-use, or NULL */
  const char *symbol_order;   /* lld --symbol-ordering-file, or NULL */
  const char *only;           /* compile just this source (benchmarks), or NULL */
  int jobs;                   /* 0: auto (1, or 2 while MemAvailable > 1.5 GB); max 2 */
  unsigned min_mem_mb;        /* 0: 400 */
  int max_temp_c;             /* 0: 85 */
  int force;                  /* rebuild even if objects are up to date */
  /* Temperature source. Apps cannot read /sys/class/thermal on many devices
   * (Huawei: permission denied), so the caller can supply it: read_temp_c
   * (e.g. from the battery broadcast / thermal HAL via JNI), or temp_file (a
   * file holding degrees C, refreshed by someone else). Fallback: hottest
   * readable thermal zone, else unknown (-1: the thermal guard is off). */
  int (*read_temp_c)(void *user);
  const char *temp_file;
  NwiiBuildCallback callback;
  void *user;
  volatile int *cancel;       /* set non-zero to stop (jobs are killed) */
} NwiiBuildConfig;

enum NwiiBuildResult {
  NWII_BUILD_OK = 0,
  NWII_BUILD_ERR_TOOLCHAIN = 1,
  NWII_BUILD_ERR_RECIPE = 2,
  NWII_BUILD_ERR_COMPILE = 3,
  NWII_BUILD_ERR_LINK = 4,
  NWII_BUILD_ERR_LOW_MEMORY = 5, /* aborted by the guard; rerun to resume */
  NWII_BUILD_ERR_THERMAL = 6,    /* too hot for too long; rerun to resume */
  NWII_BUILD_ERR_CANCELLED = 7,
  NWII_BUILD_ERR_VERIFY = 8
};

/* Unpacks assets/nwii-tc/ from the APK into toolchain_dir (skipped when its
 * VERSION matches) and links the libraries' sonames to native_lib_dir.
 * Returns 0 or -1 with a message in `error`. */
int nwii_tc_install(const char *apk_path, const char *native_lib_dir, const char *toolchain_dir,
                    char *error, size_t error_size);

/* Compiles every source of the export's recipe, then links cfg->output.
 * Returns an NwiiBuildResult; `error` gets a message. */
int nwii_build_game(const NwiiBuildConfig *cfg, char *error, size_t error_size);

/* dlopen()s a built libgame.so (RTLD_NOW: every runtime import must resolve)
 * and checks nwii_game_api_v1()'s ABI version/size/entry point. The runtime
 * (libnwiiruntime.so) must be loadable: already loaded in the app, or on
 * LD_LIBRARY_PATH for a standalone process. Returns 0 or NWII_BUILD_ERR_VERIFY. */
int nwii_build_verify(const char *libgame, char *error, size_t error_size);

#ifdef __cplusplus
}
#endif
