// Native decoder for THP video frames (the JPEG variant used by the
// Nintendo THP format). Self-contained: no runtime dependencies, so it can
// be tested on its own against a reference JPEG decoder.
#pragma once
#include <cstddef>
#include <cstdint>

namespace nwii::thp {

class FrameDecoder {
public:
    // Parses the markers up to and including SOS. Returns 0 or a THP SDK
    // error code (the same values THPVideoDecode returns).
    int parse(const uint8_t* data, size_t size);

    int width() const { return width_; }
    int height() const { return height_; }

    // Decodes the scan into GX I8 tiled planes: Y is width x height, U and V
    // are width/2 x height/2 (4:2:0). Call only after parse() returned 0.
    void decode(uint8_t* y, uint8_t* u, uint8_t* v);

private:
    struct Huffman {
        uint16_t fast[512];     // 9-bit lookup: (length << 8) | value, 0 = slow
        // AC only: code and magnitude in one 9-bit lookup, as in stb_image:
        // (value << 8) | (run << 4) | total length, 0 = not representable.
        int16_t fast_ac[512];
        int32_t maxcode[18];    // largest code of each length, -1 if none
        int32_t valoff[17];     // vals index minus first code of each length
        uint8_t vals[256];
        bool build(const uint8_t counts[16], const uint8_t* values, int nvalues);
    };

    struct Component {
        uint8_t id = 0, h = 1, v = 1, tq = 0, td = 0, ta = 0;
        int pred = 0;
    };

    Huffman dc_[4] = {}, ac_[4] = {};
    uint16_t qt_[4][64] = {};   // zig-zag order, as stored in DQT
    Component comp_[3];
    int width_ = 0, height_ = 0;
    int restart_interval_ = 0;
    const uint8_t* scan_ = nullptr;
    const uint8_t* end_ = nullptr;
};

} // namespace nwii::thp
