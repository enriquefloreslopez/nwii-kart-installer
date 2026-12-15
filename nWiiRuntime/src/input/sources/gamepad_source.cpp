#include "gamepad_source.h"
#include "runtime/config.h"
#include "runtime/env.h"
#include <SDL.h>
#include <cmath>
#include <algorithm>

namespace nwii::runtime::input {

namespace {

// Xbox-style layout for Mario Kart Wii's GameCube controls:
// RT accelerate (A), LT brake/reverse (B), RB drift (R), LB item (L),
// left stick steer, D-pad tricks, A/B confirm/back in menus.
void map_gamecube(SDL_GameController* c, GameCubePadState& pad) {
    const auto button = [c](SDL_GameControllerButton b) {
        return SDL_GameControllerGetButton(c, b) != 0;
    };
    const auto axis = [c](SDL_GameControllerAxis a) {
        return static_cast<int>(SDL_GameControllerGetAxis(c, a));
    };
    const int lt = std::max(0, axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT));
    const int rt = std::max(0, axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
    constexpr int kTriggerPress = 8000;

    uint16_t b = 0;
    if (button(SDL_CONTROLLER_BUTTON_A) || rt > kTriggerPress) b |= 0x0100;  // A
    if (button(SDL_CONTROLLER_BUTTON_B) || lt > kTriggerPress) b |= 0x0200;  // B
    if (button(SDL_CONTROLLER_BUTTON_X)) b |= 0x0400;                        // X
    if (button(SDL_CONTROLLER_BUTTON_Y)) b |= 0x0800;                        // Y
    if (button(SDL_CONTROLLER_BUTTON_START) || button(SDL_CONTROLLER_BUTTON_BACK))
        b |= 0x1000;                                                         // Start
    if (button(SDL_CONTROLLER_BUTTON_DPAD_UP)) b |= 0x0008;
    if (button(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) b |= 0x0004;
    if (button(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) b |= 0x0001;
    if (button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) b |= 0x0002;
    const bool item = button(SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    const bool drift = button(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    if (item) b |= 0x0040;   // L
    if (drift) b |= 0x0020;  // R
    pad.buttons |= b;

    const auto stick = [](int v, bool invert) -> int8_t {
        constexpr int kDead = 7000;
        if (std::abs(v) <= kDead) return 0;
        float f = (std::abs(v) - kDead) / float(32767 - kDead);
        f = std::min(f, 1.0f) * (v < 0 ? -1.0f : 1.0f) * (invert ? -1.0f : 1.0f);
        return static_cast<int8_t>(std::lround(f * 100.0f));  // GC range ~±100
    };
    if (int8_t x = stick(axis(SDL_CONTROLLER_AXIS_LEFTX), false)) pad.stick_x = x;
    if (int8_t y = stick(axis(SDL_CONTROLLER_AXIS_LEFTY), true)) pad.stick_y = y;
    if (int8_t x = stick(axis(SDL_CONTROLLER_AXIS_RIGHTX), false)) pad.substick_x = x;
    if (int8_t y = stick(axis(SDL_CONTROLLER_AXIS_RIGHTY), true)) pad.substick_y = y;

    if (item) pad.trigger_l = 255;
    if (drift) pad.trigger_r = 255;
}

// WPAD core button bits (KPADStatus.hold).
constexpr uint32_t kWpadLeft = 0x0001, kWpadRight = 0x0002, kWpadDown = 0x0004,
                   kWpadUp = 0x0008, kWpadPlus = 0x0010, kWpad2 = 0x0100,
                   kWpad1 = 0x0200, kWpadB = 0x0400, kWpadMinus = 0x1000;

// The same controller as a sideways Wii Remote in the Wii Wheel, for when the
// game registered player 1 with the Wii Remote (touch screen / mouse) and so
// ignores the GameCube port. Returns true if the controller had any input.
//   left stick X -> wheel tilt          RT / A -> 2 (accelerate, menu OK)
//   LT / B -> 1 (brake, menu back)      RB -> B trigger (drift)
//   LB -> D-pad up (use item)           D-pad -> D-pad (menus, items)
//   X / Y -> shake (trick)              Start -> +, Back/View -> -
bool map_wii_wheel(SDL_GameController* c, WiimoteState& mote) {
    const auto button = [c](SDL_GameControllerButton b) {
        return SDL_GameControllerGetButton(c, b) != 0;
    };
    const auto axis = [c](SDL_GameControllerAxis a) {
        return static_cast<int>(SDL_GameControllerGetAxis(c, a));
    };
    constexpr int kTriggerPress = 8000;

    uint32_t b = 0;
    if (button(SDL_CONTROLLER_BUTTON_A) || axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > kTriggerPress)
        b |= kWpad2;
    if (button(SDL_CONTROLLER_BUTTON_B) || axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT) > kTriggerPress)
        b |= kWpad1;
    if (button(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) b |= kWpadB;
    if (button(SDL_CONTROLLER_BUTTON_START)) b |= kWpadPlus;
    if (button(SDL_CONTROLLER_BUTTON_BACK)) b |= kWpadMinus;
    // Held sideways (IR end to the left) the remote's D-pad is rotated: what
    // the player presses as "up" is the remote's RIGHT, "left" is its UP.
    // The game undoes that rotation for a sideways remote.
    if (button(SDL_CONTROLLER_BUTTON_DPAD_UP) || button(SDL_CONTROLLER_BUTTON_LEFTSHOULDER))
        b |= kWpadRight;
    if (button(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) b |= kWpadLeft;
    if (button(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) b |= kWpadUp;
    if (button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) b |= kWpadDown;

    // Tilt: KPAD acc is in g, Z along the remote's long axis, Y through its
    // face, X across it. In the wheel gravity sits on X at rest; turning the
    // wheel by angle t moves it onto Z: acc = (-cos t, 0, -sin t), t > 0 =
    // right. NWII_WHEEL_INVERT=1 flips the steering direction if it comes
    // out mirrored on the tablet.
    static const bool invert = [] {
        const char* v = NWII_GETENV("NWII_WHEEL_INVERT");
        return v && v[0] == '1';
    }();
    const int lx = axis(SDL_CONTROLLER_AXIS_LEFTX);
    constexpr int kDead = 7000;
    float steer = 0.0f;
    if (std::abs(lx) > kDead)
        steer = std::min(1.0f, (std::abs(lx) - kDead) / float(32767 - kDead)) * (lx < 0 ? -1.0f : 1.0f);
    if (invert) steer = -steer;
    const float t = steer * 1.2f;  // full stick ~ 70 degrees of wheel
    mote.accel_x = -std::cos(t);
    mote.accel_y = 0.0f;
    mote.accel_z = -std::sin(t);

    // Trick: a Wii Wheel trick is a flick; alternate a strong jolt on the
    // face axis every frame while X/Y is held.
    static bool flip = false;
    const bool trick = button(SDL_CONTROLLER_BUTTON_X) || button(SDL_CONTROLLER_BUTTON_Y);
    if (trick) {
        flip = !flip;
        mote.accel_y = flip ? 2.5f : -2.5f;
    }

    // Gamepad wins over touch while it is being used: its buttons replace
    // what the touch screen pressed on this remote. The pointer (ir_x/ir_y)
    // stays with the touch screen.
    const bool active = b != 0 || steer != 0.0f || trick;
    if (active) mote.buttons = b;
    return active;
}

}  // namespace

GamepadSource::~GamepadSource() {
    for (auto* controller : controllers) {
        if (controller) SDL_GameControllerClose(controller);
    }
}

void GamepadSource::update(GameCubePadState pads[4], WiimoteState motes[4]) {
    auto& cfg = nwii::runtime::Config::get();
    int mode = cfg.input_mode;
    bool want_pointer = (mode == 3 || mode == 4);

    for (auto& controller : controllers) {
        if (controller && !SDL_GameControllerGetAttached(controller)) {
            SDL_GameControllerClose(controller);
            controller = nullptr;
        }
    }
    // Which controller did the game give this player? The sources before us
    // (touch screen as mouse, keyboard) press the Wii Remote and the GC pad at
    // once, and MKWii then registers the Wii Remote (Wii Wheel). So: remote
    // buttons pressed on a channel with no physical controller => the game is
    // on the Wii Remote there, and a controller connected later must drive
    // that same remote. NWII_PAD_WHEEL=1 forces this, =0 disables it.
    static const char* force_wheel = NWII_GETENV("NWII_PAD_WHEEL");
    for (size_t i = 0; i < controllers.size(); ++i) {
        if (!controllers[i] && motes[i].err == 0 && motes[i].buttons != 0 && !wheel[i]) {
            wheel[i] = true;
            SDL_Log("Player %d uses the Wii Remote (touch); a controller will drive it as a Wii Wheel",
                    static_cast<int>(i) + 1);
        }
    }

    auto slot = std::find(controllers.begin(), controllers.end(), nullptr);
    for (int device = 0; slot != controllers.end() && device < SDL_NumJoysticks(); ++device) {
        if (!SDL_IsGameController(device)) continue;
        const auto id = SDL_JoystickGetDeviceInstanceID(device);
        if (std::any_of(controllers.begin(), controllers.end(), [id](auto* controller) {
            return controller && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller)) == id;
        })) continue;

        if (auto* controller = SDL_GameControllerOpen(device)) {
            *slot = controller;
            SDL_Log("Controller connected: %s", SDL_GameControllerName(controller));
            slot = std::find(slot, controllers.end(), nullptr);
        }
    }

    for (size_t i = 0; i < controllers.size(); ++i) {
        auto* controller = controllers[i];
        if (!controller) continue;

        pads[i].err = 0;
        if (want_pointer) motes[i].err = 0;

        if (want_pointer) {
            float dx = 0.0f, dy = 0.0f;
            
            if (SDL_GameControllerHasSensor(controller, SDL_SENSOR_GYRO)) {
                SDL_GameControllerSetSensorEnabled(controller, SDL_SENSOR_GYRO, SDL_TRUE);
                float data[3];
                if (SDL_GameControllerGetSensorData(controller, SDL_SENSOR_GYRO, data, 3) == 0) {
                    dx = data[0] * cfg.gyro_sensitivity;
                    dy = data[1] * cfg.gyro_sensitivity;
                }
            } else {
                int rx = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTX);
                int ry = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTY);
                
                if (std::abs(rx) > 8000) dx = (rx / 32767.0f);
                if (std::abs(ry) > 8000) dy = (ry / 32767.0f);
            }
            float speed = (mode == 4)
                ? 0.10f * cfg.gyro_sensitivity
                : 0.05f * cfg.pointer_speed;
            motes[i].ir_x += dx * speed;
            motes[i].ir_y += dy * speed;
            if (motes[i].ir_x < 0.0f) motes[i].ir_x = 0.0f;
            if (motes[i].ir_x > 1.0f) motes[i].ir_x = 1.0f;
            if (motes[i].ir_y < 0.0f) motes[i].ir_y = 0.0f;
            if (motes[i].ir_y > 1.0f) motes[i].ir_y = 1.0f;

            motes[i].accel_x = dx;
            motes[i].accel_y = dy;
            motes[i].accel_z = 1.0f;
        }

        if (!want_pointer) {
            // Classic/default modes: the controller is a GameCube pad only.
            // Feeding the Wii Remote too made the game take it as a Wii
            // Wheel (tilt steering, 2 = accelerate), so the stick did nothing.
            const bool as_wheel = force_wheel ? force_wheel[0] == '1' : wheel[i];
            if (!as_wheel) {
                map_gamecube(controller, pads[i]);
                continue;
            }
            // Wheel: the menus read every port, so one press fed to both the
            // GC pad and the remote moved the cursor twice. Buttons and D-pad
            // go to the remote only; the GC pad keeps just the stick (menu
            // navigation; ignored in the race, where the remote is the player).
            motes[i].err = 0;
            map_wii_wheel(controller, motes[i]);
            GameCubePadState stick_only{};
            map_gamecube(controller, stick_only);
            if (stick_only.stick_x) pads[i].stick_x = stick_only.stick_x;
            if (stick_only.stick_y) pads[i].stick_y = stick_only.stick_y;
            continue;
        }

        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_A)) motes[i].buttons |= 0x0800;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_B)) motes[i].buttons |= 0x0400; 
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_X)) motes[i].buttons |= 0x0200;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_Y)) motes[i].buttons |= 0x0100;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_START)) motes[i].buttons |= 0x0010; 
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_BACK)) motes[i].buttons |= 0x1000;  
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_GUIDE)) motes[i].buttons |= 0x8000;  // Home 
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_DPAD_UP)) motes[i].buttons |= 0x0008;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) motes[i].buttons |= 0x0004;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_DPAD_LEFT)) motes[i].buttons |= 0x0001;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) motes[i].buttons |= 0x0002;

        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_A)) pads[i].buttons |= 0x0100; 
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_B)) pads[i].buttons |= 0x0200; 
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_START)) pads[i].buttons |= 0x1000;  
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_X)) pads[i].buttons |= 0x0400; 
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_Y)) pads[i].buttons |= 0x0800; 
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_DPAD_UP)) pads[i].buttons |= 0x0008;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_DPAD_DOWN)) pads[i].buttons |= 0x0004;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_DPAD_LEFT)) pads[i].buttons |= 0x0001;
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) pads[i].buttons |= 0x0002;
        const bool left_shoulder = SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
        const bool right_shoulder = SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
        if (left_shoulder) pads[i].buttons |= 0x0040;
        if (right_shoulder) pads[i].buttons |= 0x0020;
        if (SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16384) pads[i].buttons |= 0x0010; 

        int lx = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTX);
        int ly = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTY);
        if (std::abs(lx) > 8000) pads[i].stick_x = (int8_t)((lx / 32767.0f) * 127.0f);
        if (std::abs(ly) > 8000) pads[i].stick_y = (int8_t)((-ly / 32767.0f) * 127.0f); 
        
        if (!want_pointer) {
            int rx = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTX);
            int ry = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTY);
            if (std::abs(rx) > 8000) pads[i].substick_x = (int8_t)((rx / 32767.0f) * 127.0f);
            if (std::abs(ry) > 8000) pads[i].substick_y = (int8_t)((-ry / 32767.0f) * 127.0f);
        }
        
        const auto left_trigger = static_cast<uint8_t>(
            SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) * 255 / 32767);
        const auto right_trigger = static_cast<uint8_t>(
            SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) * 255 / 32767);
        pads[i].trigger_l = left_shoulder ? 255 : std::max(pads[i].trigger_l, left_trigger);
        pads[i].trigger_r = right_shoulder ? 255 : std::max(pads[i].trigger_r, right_trigger);
    }
}

} 
