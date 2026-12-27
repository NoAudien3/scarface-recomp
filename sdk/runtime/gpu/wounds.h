#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "gpu/state.h"

// Blood on a wounded character: its skinned mesh drawn once more over itself with a blood texture, as strong at each
// vertex as the wound of the bone it follows. Scarface's PlayStation 2 release does this; the Xbox one keeps count of
// the wounds and draws nothing.
namespace gpu {

struct Wounds {
    uint32_t texture = 0;  // guest D3DTexture, 0 for no wounds
    float opacity = 1;     // the character's own, less while it fades out
    std::vector<std::array<float, 2>> bones;  // by palette entry: front and back, 0 to 1
};

// what a skinning program does with its bones
struct SkinProgram {
    int palette = -1;  // the first constant register it reads bones from, -1 when it reads none
    int normal = -1;   // the input with the normal, -1 when not found
};
SkinProgram FindSkin(const VertexShader& vs);

// the program again, with each register's wound; bone_of: the palette entry loaded in a register, or -1. Null when the
// program is not a skinning one
std::shared_ptr<VertexShader> WoundShader(const VertexShader& vs, const Wounds& w, const std::array<int16_t, 192>& bone_of);

// The state of the blood's draw, for as long as this lives; the state is then as it was
class WoundPass {
public:
    WoundPass(State& s, const Wounds& w, const std::array<int16_t, 192>& bone_of);
    ~WoundPass();
    WoundPass(const WoundPass&) = delete;
    WoundPass& operator=(const WoundPass&) = delete;
    bool Drawn() const { return drawn_; }

private:
    void Simple(uint32_t method, uint32_t v);

    State& s_;
    bool drawn_ = false;
    std::vector<std::array<uint32_t, 2>> simple_;  // method, value before
    decltype(State::rs) rs_;
    decltype(State::tss) tss_;
    decltype(State::textures) textures_;
    std::shared_ptr<VertexShader> vs_;
    std::shared_ptr<PixelShader> ps_;
};

}  // namespace gpu
