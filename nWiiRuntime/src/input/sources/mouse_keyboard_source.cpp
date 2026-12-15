#include "mouse_keyboard_source.h"
#include "runtime/config.h"
#include <SDL.h>
#include <algorithm>

namespace nwii::runtime::input {

void MouseKeyboardSource::update(GameCubePadState pads[4], WiimoteState motes[4]) {
    int mx, my;
    uint32_t mouse_state = SDL_GetMouseState(&mx, &my);
    const Uint8 *keys = SDL_GetKeyboardState(NULL);
    // Android turns a gamepad's D-pad and left stick into DPAD key events too,
    // which SDL reports as arrow keys. With a controller attached the arrows
    // would repeat what GamepadSource already fed, and one press moved menu
    // cursors two places. So arrows count only with no game controller.
    bool pad_attached = false;
    for (int j = 0; j < SDL_NumJoysticks() && !pad_attached; ++j)
        pad_attached = SDL_IsGameController(j);
    const auto arrow = [&](SDL_Scancode sc) { return !pad_attached && keys[sc]; };

    motes[0].err = 0; 
    int w = nwii::runtime::Config::get().window_width;
    int h = nwii::runtime::Config::get().window_height;
    if (SDL_Window* window = SDL_GetMouseFocus())
        SDL_GetWindowSize(window, &w, &h);
    motes[0].ir_x = std::clamp(static_cast<float>(mx) / std::max(1, w), 0.0f, 1.0f);
    motes[0].ir_y = std::clamp(static_cast<float>(my) / std::max(1, h), 0.0f, 1.0f);

    const bool primary = keys[SDL_SCANCODE_W] || keys[SDL_SCANCODE_SPACE] ||
                         (mouse_state & SDL_BUTTON(SDL_BUTTON_LEFT));
    const bool secondary = keys[SDL_SCANCODE_S] || (mouse_state & SDL_BUTTON(SDL_BUTTON_RIGHT));
    if (primary) motes[0].buttons |= 0x0800;
    if (secondary) motes[0].buttons |= 0x0400;
    if (keys[SDL_SCANCODE_RETURN]) motes[0].buttons |= 0x0010; 
    if (keys[SDL_SCANCODE_BACKSPACE]) motes[0].buttons |= 0x1000;
    if (arrow(SDL_SCANCODE_UP)) motes[0].buttons |= 0x0008; 
    if (arrow(SDL_SCANCODE_DOWN)) motes[0].buttons |= 0x0004; 
    if (arrow(SDL_SCANCODE_LEFT)) motes[0].buttons |= 0x0001; 
    if (arrow(SDL_SCANCODE_RIGHT)) motes[0].buttons |= 0x0002; 

    pads[0].err = 0; 
    if (primary) pads[0].buttons |= 0x0100;
    if (secondary) pads[0].buttons |= 0x0200;
    if (keys[SDL_SCANCODE_LSHIFT]) {
        pads[0].buttons |= 0x0020;
        pads[0].trigger_r = 255;
    }
    if (keys[SDL_SCANCODE_E] || (mouse_state & SDL_BUTTON(SDL_BUTTON_MIDDLE))) {
        pads[0].buttons |= 0x0040;
        pads[0].trigger_l = 255;
    }
    if (keys[SDL_SCANCODE_ESCAPE]) pads[0].buttons |= 0x1000;
    if (keys[SDL_SCANCODE_RETURN]) pads[0].buttons |= 0x1000;
    if (arrow(SDL_SCANCODE_UP)) pads[0].buttons |= 0x0008;
    if (arrow(SDL_SCANCODE_DOWN)) pads[0].buttons |= 0x0004;
    if (arrow(SDL_SCANCODE_LEFT)) pads[0].buttons |= 0x0001;
    if (arrow(SDL_SCANCODE_RIGHT)) pads[0].buttons |= 0x0002;
    if (keys[SDL_SCANCODE_W]) pads[0].stick_y = 127;
    if (keys[SDL_SCANCODE_S]) pads[0].stick_y = -128;
    const bool right = keys[SDL_SCANCODE_D] || arrow(SDL_SCANCODE_RIGHT);
    const bool left = keys[SDL_SCANCODE_A] || arrow(SDL_SCANCODE_LEFT);
    pads[0].stick_x = static_cast<int8_t>((right - left) * 127);
}

} 
