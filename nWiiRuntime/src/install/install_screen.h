#pragma once
#include <filesystem>

struct SDL_Window;

namespace nwii::install {

// First-run installer: finds a .rvz in `sources`, extracts the game into
// `target` while showing progress, then deletes the image. Without an image
// it explains where to copy it. Returns true once the game is installed.
bool run_install_screen(SDL_Window* window, const std::filesystem::path& sources,
                        const std::filesystem::path& target);

}
