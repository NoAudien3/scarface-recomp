// host tests of the parts that need neither a console nor the game
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "../kbm_none.cpp"
#include "../pad_map.h"
#include "../tiling.h"
#include "kernel/memory.h"

#define CHECK(x) do { if (!(x)) { std::printf("FAILED %s:%d %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

int main() {
    // every pixel gets its own place inside the buffer
    constexpr uint32_t w = 1920, h = 1080;
    tiling::Map map(w, h);
    std::vector<bool> used(tiling::BufferPixels(w, h));
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t o = map.At(x, y);
            CHECK(o == tiling::Offset(x, y, w) && o < used.size() && !used[o]);
            used[o] = true;
        }

    ScePadData d{};
    d.connected = 1, d.lx = 255, d.ly = 0, d.rx = 128, d.ry = 255, d.l2 = 7, d.r2 = 200;
    d.buttons = 0x4000 | 0x10 | 0x100000;  // cross, up, touch pad
    input::Pad p = pad_map::ToXbox(d);
    CHECK(p.connected && p.buttons == (1 | 32) && p.analog[0] == 255 && !p.analog[1]);
    CHECK(p.lx == 32767 && p.ly == 32767 && p.rx == 0 && p.ry == -32767 && p.analog[6] == 7 && p.analog[7] == 200);

    // 16 KB host pages under 4 KB guest pages
    CHECK(mem::Init());
    uint8_t* b = mem::Base();
    mem::Commit(0x401000, 0x3000);
    b[0x401000] = 1, b[0x402000] = 2, b[0x403FFF] = 3;
    mem::Decommit(0x402000, 0x1000);
    CHECK(b[0x401000] == 1 && b[0x403FFF] == 3 && !mem::IsCommitted(0x402000));
    mem::Commit(0x402000, 0x1000);
    CHECK(b[0x402000] == 0);
    b[0x402000] = 4;
    mem::Decommit(0x401000, 0x3000);
    mem::Commit(0x401000, 0x3000);
    CHECK(!b[0x401000] && !b[0x402000] && !b[0x403FFF]);
    // both physical windows show the same memory
    b[mem::kContiguousBase + 0x1234] = 9;
    CHECK(b[mem::kWriteCombineBase + 0x1234] == 9);

    // the look tutorial takes L1 for L2, R1 for R2 and the other way round, and nothing else does
    auto put = [b](uint32_t va, uint32_t v) { std::memcpy(b + va, &v, 4); };
    input::Pad left{}, white{};
    left.analog[6] = 90, white.analog[5] = 255;
    input::Pad same = left;
    kbm::Pad(0, same);
    CHECK(!kbm::LookTutorialActive() && !same.analog[5]);
    mem::Commit(0x471000, 0x1000), mem::Commit(0x500000, 0x1000);
    put(0x471468, 0x500000);                                           // a map that is not active, then the tutorial's
    put(0x500004, 0x500200), put(0x500024, 0x500100), put(0x500104, 0x500200);
    std::strcpy(reinterpret_cast<char*>(b + 0x500200), "HUDLookTutorialActionMap");
    CHECK(!kbm::LookTutorialActive());
    b[0x50012A] = 1;
    CHECK(kbm::LookTutorialActive());
    kbm::Pad(0, left), kbm::Pad(0, white);
    CHECK(left.analog[5] == 90 && left.analog[6] == 90 && white.analog[6] == 255 && !white.analog[7] && !white.analog[4]);
    input::Pad right{}, black{};
    right.analog[7] = 60, black.analog[4] = 255;
    kbm::Pad(0, right), kbm::Pad(0, black);
    CHECK(right.analog[4] == 60 && !right.analog[6] && black.analog[7] == 255 && !black.analog[5]);
    b[0x500203] = 'X';
    CHECK(!kbm::LookTutorialActive());
    std::puts("unit tests passed");
}
