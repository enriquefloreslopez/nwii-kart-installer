#pragma once
#include <string>

namespace nwii::runtime::audio {

// Opens the device at its native rate (48 kHz float on the tablet) and
// starts pulling the game's 32 kHz stream through the resampler.
bool open();
void close();
void pause(bool paused);
// One-line summary for the periodic stats (rates over the last 5 s).
std::string stats();

}
