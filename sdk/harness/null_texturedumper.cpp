// no texture packs or dumps: those need Windows' image codecs
#include "gpu/texturedumper.h"

namespace gpu::texturedumper {

bool Update() { return false; }
uint32_t Generation() { return 0; }
bool Replacing() { return false; }
void SetControllerGlyphOverride(bool) {}
uint64_t ControllerGlyphOverrideKey(uint64_t key) { return key; }
uint64_t Key(const TextureDesc&, const FormatInfo&, const uint8_t*, const uint32_t*) { return 0; }
void Dump(uint64_t, const TextureDesc&, const uint8_t*, const uint32_t*) {}
Lookup Take(uint64_t, Image&) { return Lookup::None; }

}  // namespace gpu::texturedumper
