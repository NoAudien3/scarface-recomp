#pragma once
#include "core/input.h"
#include "sce.h"

namespace pad_map {

inline int16_t Axis(uint8_t v, bool invert) {
    int d = int(v) - 128;
    if (d > -10 && d < 10) return 0;  // the sticks rest a little off centre
    int s = d < 0 ? d * 256 : d * 32767 / 127;
    if (invert) s = -s;
    return int16_t(s > 32767 ? 32767 : s < -32768 ? -32768 : s);
}

// DualSense report to the console's pad: cross A, circle B, square X, triangle Y, touch pad Back. The shoulder buttons are where the PS2 game has
// them, which its own names in the Xbox game agree with: L1 left trigger, R1 right trigger, L2 white, R2 black
inline input::Pad ToXbox(const ScePadData& d) {
    static constexpr struct { uint32_t from; uint16_t to; } kDigital[] = {
        {0x10, 1}, {0x40, 2}, {0x80, 4}, {0x20, 8},  // d-pad up, down, left, right
        {0x08, 16}, {0x100000, 32}, {0x02, 64}, {0x04, 128}};  // options, touch pad, L3, R3
    static constexpr struct { uint32_t from; int to; } kAnalog[] = {
        {0x4000, 0}, {0x2000, 1}, {0x8000, 2}, {0x1000, 3}, {0x800, 7}, {0x400, 6}};
    input::Pad p;
    p.connected = d.connected != 0;
    if (!p.connected || d.buttons & 0x80000000) return p;  // or its input goes to the system's own screens
    for (auto& m : kDigital)
        if (d.buttons & m.from) p.buttons |= m.to;
    for (auto& m : kAnalog)
        if (d.buttons & m.from) p.analog[m.to] = 255;
    p.analog[5] = d.l2;
    p.analog[4] = d.r2;
    p.lx = Axis(d.lx, false), p.ly = Axis(d.ly, true);
    p.rx = Axis(d.rx, false), p.ry = Axis(d.ry, true);
    return p;
}

}  // namespace pad_map
