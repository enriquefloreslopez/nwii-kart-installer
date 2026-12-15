#pragma once
#include "input/input_source.h"
#include <SDL_gamecontroller.h>
#include <array>

namespace nwii::runtime::input {

class GamepadSource : public IInputSource {
public:
    GamepadSource() = default;
    ~GamepadSource() override;

    void update(GameCubePadState pads[4], WiimoteState motes[4]) override;

private:
    std::array<SDL_GameController*, 4> controllers{};
    // Per channel: the game took the (touch-driven) Wii Remote, so a
    // controller there is fed as a Wii Wheel too (see update()).
    std::array<bool, 4> wheel{};
};

} 
