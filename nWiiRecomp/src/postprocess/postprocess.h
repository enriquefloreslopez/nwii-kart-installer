// C++ API of the post-export passes (nwii_postprocess is the C entry point).
#pragma once
#include <string>

#include "nwii/nwii_tools.h"
#include "pp_passes.h"

namespace nwii::pp {

struct Options {
    int threads = 0;  // <= 0: hardware threads
#ifdef _WIN32
    bool crlf = true;  // Python's write_text on Windows
#else
    bool crlf = false;
#endif
    nwii_progress_cb cb = nullptr;
    void* user = nullptr;
};

// Reads the [postprocess] table of a recipe TOML into r / o (throws on errors).
void load_recipe(const std::string& path, Recipe& r, Options& o);
// Runs the nine passes on an export directory in place (throws on errors).
Stats run(const std::string& export_dir, const Recipe& r, const Options& o);

const std::string& last_error();
void set_last_error(std::string e);

}  // namespace nwii::pp
