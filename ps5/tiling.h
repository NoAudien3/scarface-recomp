#pragma once
// The PS5 scans out 32 bit frames in 64 KB tiles of 128 x 128 pixels, four of them interleaved by the pixel's address
// bits. Address layout from the ps5-payload-dev SDL port's SDL_ps5tilemap.c (zlib licence, (C) 2026 John Tornblom).
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tiling {

constexpr uint32_t kTileW = 512, kTileH = 128;

constexpr uint32_t InTile(uint32_t x, uint32_t y) {
    auto b = [](uint32_t v, int n) { return v >> n & 1; };
    return b(x, 0) | b(x, 1) << 1 | b(y, 0) << 2 | b(y, 1) << 3 | b(y, 2) << 4 | b(x, 2) << 5 |
           (b(x, 3) ^ b(y, 3)) << 6 | (b(x, 4) ^ b(y, 4)) << 7 | (b(x, 6) ^ b(y, 5)) << 8 | (b(x, 5) ^ b(y, 6)) << 9 |
           b(y, 3) << 10 | b(x, 4) << 11 | b(y, 6) << 12 | b(x, 6) << 13 | b(x, 7) << 14 | b(x, 8) << 15;
}

// pixel index in a buffer of this width
constexpr uint32_t Offset(uint32_t x, uint32_t y, uint32_t width) {
    return x / kTileW * (kTileW * kTileH) + y / kTileH * (kTileH * width) + InTile(x % kTileW, y % kTileH);
}

constexpr size_t BufferPixels(uint32_t w, uint32_t h) {
    return size_t((h - 1) / kTileH) * kTileH * w + size_t((w - 1) / kTileW) * kTileW * kTileH + kTileW * kTileH;
}

// the address bits of x and y combine with xor, so a table per axis gives every pixel
class Map {
public:
    Map(uint32_t w, uint32_t h) : w_(w), x_(w), y_(h) {
        for (uint32_t x = 0; x < w; x++) x_[x] = {x / kTileW * (kTileW * kTileH), InTile(x % kTileW, 0)};
        for (uint32_t y = 0; y < h; y++) y_[y] = {y / kTileH * (kTileH * w), InTile(0, y % kTileH)};
    }
    uint32_t At(uint32_t x, uint32_t y) const { return x_[x].tile + y_[y].tile + (x_[x].in ^ y_[y].in); }

private:
    struct Part {
        uint32_t tile, in;
    };
    uint32_t w_;
    std::vector<Part> x_, y_;
};

}  // namespace tiling
