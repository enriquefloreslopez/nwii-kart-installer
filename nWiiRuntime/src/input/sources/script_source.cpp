#include "script_source.h"
#include <fstream>
#include <iostream>
#include <sstream>

namespace nwii::runtime::input {

namespace {

struct ButtonName {
    const char* name;
    uint16_t pad;     // GameCube PAD bits
    uint32_t mote;    // Wii Remote bits (WPAD_BUTTON_*)
    int8_t stick_x, stick_y;
};

constexpr ButtonName button_names[] = {
    {"A", 0x0100, 0x0800, 0, 0},     {"B", 0x0200, 0x0400, 0, 0},
    {"X", 0x0400, 0, 0, 0},          {"Y", 0x0800, 0, 0, 0},
    {"START", 0x1000, 0x0010, 0, 0}, {"PLUS", 0x1000, 0x0010, 0, 0},
    {"MINUS", 0, 0x1000, 0, 0},      {"HOME", 0, 0x8000, 0, 0},
    {"ONE", 0, 0x0200, 0, 0},        {"TWO", 0, 0x0100, 0, 0},
    {"Z", 0x0010, 0, 0, 0},          {"L", 0x0040, 0, 0, 0},
    {"R", 0x0020, 0, 0, 0},
    {"UP", 0x0008, 0x0008, 0, 100},  {"DOWN", 0x0004, 0x0004, 0, -100},
    {"LEFT", 0x0001, 0x0001, -100, 0}, {"RIGHT", 0x0002, 0x0002, 100, 0},
};

}

ScriptSource::ScriptSource(const std::string& path) {
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream fields(line);
        std::string buttons;
        Step step;
        if (!(fields >> buttons >> step.duration_ms)) continue;
        // Optional pointer position (fractions of the screen); it stays
        // until a later step moves it.
        float px, py;
        if (fields >> px >> py) { step.ir_x = px; step.ir_y = py; }
        // "<port0 buttons>|<port1 buttons>": the part after '|' goes to
        // GameCube pad 1 only (a second player for 2P tests).
        std::string second;
        const size_t bar = buttons.find('|');
        if (bar != std::string::npos) {
            second = buttons.substr(bar + 1);
            buttons.resize(bar);
            uses_port1 = true;
        }
        std::istringstream names(buttons);
        std::string name;
        while (std::getline(names, name, '+')) {
            for (const auto& button : button_names) {
                if (name != button.name) continue;
                step.pad_buttons |= button.pad;
                step.mote_buttons |= button.mote;
                if (button.stick_x) step.stick_x = button.stick_x;
                if (button.stick_y) step.stick_y = button.stick_y;
            }
        }
        std::istringstream names2(second);
        while (std::getline(names2, name, '+')) {
            for (const auto& button : button_names) {
                if (name != button.name) continue;
                step.pad1_buttons |= button.pad;
                if (button.stick_x) step.stick1_x = button.stick_x;
                if (button.stick_y) step.stick1_y = button.stick_y;
            }
        }
        steps.push_back(step);
    }
    if (!steps.empty())
        std::cout << "[Input] script " << path << ": " << steps.size() << " steps" << std::endl;
}

void ScriptSource::update(GameCubePadState pads[4], WiimoteState motes[4]) {
    if (steps.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    if (!started) {
        started = true;
        start = now;
    }
    auto elapsed = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count());
    const Step* current = nullptr;
    for (const auto& step : steps) {
        if (elapsed < step.duration_ms) {
            current = &step;
            break;
        }
        elapsed -= step.duration_ms;
    }
    // The controller stays connected for the whole run; buttons apply only
    // while a step is active.
    pads[0].err = 0;
    motes[0].err = 0;
    if (uses_port1) pads[1].err = 0;
    if (!current) return;
    pads[1].buttons |= current->pad1_buttons;
    if (current->stick1_x) pads[1].stick_x = current->stick1_x;
    if (current->stick1_y) pads[1].stick_y = current->stick1_y;
    if (current->ir_x >= 0.0f) { ir_x = current->ir_x; ir_y = current->ir_y; }
    if (ir_x >= 0.0f) { motes[0].ir_x = ir_x; motes[0].ir_y = ir_y; }
    pads[0].buttons |= current->pad_buttons;
    motes[0].buttons |= current->mote_buttons;
    if (current->stick_x) pads[0].stick_x = current->stick_x;
    if (current->stick_y) pads[0].stick_y = current->stick_y;
}

}
