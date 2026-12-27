#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace spirv {

enum class Stage { Vertex, Geometry, Pixel };

// descriptor set 0: b0 b1 at 0 and 1, t0 to t3 from kTextures, s0 to s3 from kSamplers. Semantics take locations in
// the order the shader declares them.
constexpr uint32_t kTextures = 2, kSamplers = 6, kBindings = 10;

// HLSL (shader model 5) to SPIR-V for Vulkan 1.1; empty after logging the errors
std::vector<uint32_t> Compile(const std::string& hlsl, const char* entry, Stage stage);

}  // namespace spirv
