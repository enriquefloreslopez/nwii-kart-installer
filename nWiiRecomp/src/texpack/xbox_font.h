// Text for the Xbox sprites with the embedded Roboto Bold (Apache-2.0,
// third_party/roboto).
#pragma once
#include <string>

#include "texpack/pipeline.h"

namespace nwii::tex {
// Draws s centred on (cx, cy) (centre of the glyphs' box), size px, over img.
bool draw_label(OutImage& img, double cx, double cy, const char* s, float px, uint8_t r, uint8_t g, uint8_t b,
                std::string& err);
}  // namespace nwii::tex
