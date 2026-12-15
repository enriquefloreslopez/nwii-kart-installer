// nwiirecomp CLI: nwiirecomp [config.toml|recipe.toml] [game_dir] [out_dir]
// (thin wrapper around nwii_recompile, see include/nwii/nwii_tools.h).
#include <cstdio>
#include <cstring>

#include "nwii/nwii_tools.h"

static void print_progress(void*, const char* stage, int, int, const char* message) {
    std::FILE* out = std::strcmp(stage, "error") == 0 ? stderr : stdout;
    std::fprintf(out, "%s\n", message);
    std::fflush(out);
}

int main(int argc, char** argv) {
    const char* config_path = (argc >= 2) ? argv[1] : "recomp_config.toml";
    const char* game_dir = (argc >= 3) ? argv[2] : nullptr;
    const char* out_dir = (argc >= 4) ? argv[3] : nullptr;
    return nwii_recompile(config_path, game_dir, out_dir, print_progress, nullptr);
}
