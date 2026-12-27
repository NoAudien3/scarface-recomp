#pragma once
#include <cstdint>
#include <vector>

// what the tests ask of the Vulkan renderer beyond gpu::Backend; it is off screen when no display is connected or
// XBE_VK_OFFSCREEN is set
namespace vulkan {

// the last presented picture of an off screen run, BGRA bytes; false on a display
bool ReadScreen(std::vector<uint8_t>& px, uint32_t& w, uint32_t& h);
uint32_t ValidationErrors();  // seen since the start, with XBE_VK_DEBUG=1

}  // namespace vulkan
