#pragma once
#include <cstdint>

namespace video {

constexpr uint32_t kWidth = 1920, kHeight = 1080;
bool Open();
// a frame of RGBA bytes, red first, scaled to fit the screen; returns once it is flipped to
void Show(const uint32_t* px, uint32_t w, uint32_t h, bool widescreen);

}  // namespace video
