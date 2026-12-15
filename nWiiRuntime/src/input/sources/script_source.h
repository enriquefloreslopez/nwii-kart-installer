#pragma once
#include "input/input_source.h"
#include <chrono>
#include <string>
#include <vector>

namespace nwii::runtime::input {

// Replays a timed button script on controller 0, for unattended tests.
// Each line is "<buttons> <milliseconds>", where buttons is "none" or names
// joined by '+': A, B, X, Y, START, Z, L, R, UP, DOWN, LEFT, RIGHT, HOME,
// MINUS, PLUS, ONE, TWO. "<buttons>|<buttons>" also drives GameCube pad 1
// (second player). Lines starting with '#' are comments. The script
// starts with the first update and stops after its last line.
class ScriptSource : public IInputSource {
public:
    explicit ScriptSource(const std::string& path);
    bool empty() const { return steps.empty(); }
    void update(GameCubePadState pads[4], WiimoteState motes[4]) override;

private:
    struct Step {
        uint16_t pad_buttons = 0;
        uint32_t mote_buttons = 0;
        int8_t stick_x = 0, stick_y = 0;
        uint16_t pad1_buttons = 0;          // GameCube pad 1 ("a|b" lines)
        int8_t stick1_x = 0, stick1_y = 0;
        uint32_t duration_ms = 0;
        float ir_x = -1.0f, ir_y = -1.0f;  // optional pointer, 0..1
    };
    std::vector<Step> steps;
    bool started = false;
    bool uses_port1 = false;               // any "a|b" line: pad 1 connected
    float ir_x = -1.0f, ir_y = -1.0f;      // last pointer the script set
    std::chrono::steady_clock::time_point start;
};

}
