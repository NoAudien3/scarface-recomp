#pragma once
#include <mutex>

#include "gpu/state.h"
#include "gpu/wounds.h"

namespace d3d {

gpu::State& State();
std::recursive_mutex& Lock();

// For hooks on a title's character drawing. Vertex constants set after SetBone(i) are bone i's matrix, until
// SetBone(-1); ForgetBones starts a new character. Draws between SetWounds and SetWounds(nullptr) are bloodied.
void ForgetBones();
void SetBone(int bone);
void SetWounds(const gpu::Wounds* wounds);

}  // namespace d3d
