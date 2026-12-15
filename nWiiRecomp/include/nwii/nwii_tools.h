/* In-process entry points of the nWiiRecomp tool chain (analyzer +
 * recompiler + post-processing), for an installer app that rebuilds the game
 * on the device from the user's own disc. The CLIs (nwiirecomp,
 * nwiipostprocess) are thin wrappers around these.
 *
 * All functions return 0 on success and nonzero on failure; the message of
 * the last failure on the calling thread is nwii_last_error(). Paths are
 * UTF-8. Not reentrant across threads for the same output directory. */
#ifndef NWII_TOOLS_H
#define NWII_TOOLS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Progress: stage is a short stable id ("load", "analyze", "sigdb", "emit",
 * "verify", "postprocess", "write"...); done/total count units of the stage
 * (total 0 when unknown); message is human-readable. May be called from
 * worker threads (serialised: never two calls at once). */
typedef void (*nwii_progress_cb)(void* user, const char* stage, int done, int total,
                                 const char* message);

/* Analyse and recompile a game. recipe: a recipe/config TOML (see
 * nWiiRecomp/recipes/). game_dir: the extracted game (sys/main.dol and
 * files/...), overrides the recipe's input_game_dir; out_dir overrides
 * output_dir. Either may be NULL to keep the recipe's value. If the recipe
 * has a [verify] table, the game files are checked against its SHA-256
 * digests first. */
int nwii_recompile(const char* recipe, const char* game_dir, const char* out_dir,
                   nwii_progress_cb cb, void* user);

/* Run the post-export passes (the C++ port of tools/postprocess.py) on an
 * export directory in place. recipe may be NULL (built-in defaults, same as
 * the Python passes without environment variables); otherwise its
 * [postprocess] table is used. threads <= 0: one per hardware thread. */
int nwii_postprocess(const char* export_dir, const char* recipe, int threads,
                     nwii_progress_cb cb, void* user);

/* Generate the improved texture pack from the extracted game (game_dir with
 * files/...) into out_dir (the runtime's files/textures): UI textures
 * upscaled, race/kart/common 3D textures sharpened 2x with mip chains, all
 * ASTC (tex_<w>x<h>_<fmt>_<fnv64>.astc + mips/<stem>.<level>.astc), and the
 * Xbox controller sprites. recipe: TOML with a [texpack] table (see
 * nWiiRecomp/recipes/rmce01-texpack.toml) or NULL for the defaults.
 * threads <= 0: one per hardware thread. Resumable: textures already listed
 * in out_dir/.texpack-done are skipped; out_dir/.texpack-complete marks a
 * finished pack. Progress stages: "xbox", "ui", "race", "resume", "done". */
int nwii_build_texpack(const char* game_dir, const char* out_dir, const char* recipe, int threads,
                       nwii_progress_cb cb, void* user);

/* Disc-file overrides (the runtime's files/overrides): the UI message
 * archives (Scene/UI/<name>_{M,U,Q}.szs) with "Nintendo GameCube" controller
 * texts changed to "Xbox Series". Port of overrides() in
 * tools/texpack/texpack.py, same output bytes. out_dir gets
 * files/Scene/UI/<archive>. Built with the texture pack generator. */
int nwii_build_overrides(const char* game_dir, const char* out_dir, nwii_progress_cb cb, void* user);

const char* nwii_last_error(void);

#ifdef __cplusplus
}
#endif

#endif
