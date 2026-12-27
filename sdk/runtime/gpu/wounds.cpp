#include "gpu/wounds.h"

#include <algorithm>

#include "gpu/shaders.h"
#include "gpu/simple_dirty.h"

namespace gpu {

std::shared_ptr<VertexShader> WoundShader(const VertexShader& vs, const Wounds& w, const std::array<int16_t, 192>& bone_of) {
    const SkinProgram skin = FindSkin(vs);
    if (skin.palette < 0) return nullptr;
    auto out = std::make_shared<VertexShader>();
    out->handle = vs.handle;
    out->program = vs.program;
    out->program_type = vs.program_type;
    out->inputs = vs.inputs;
    out->stream_stride = vs.stream_stride;
    out->wounds.resize(192);
    // bones nobody saw loaded: a palette of 4 x 3 matrices, one after the other
    constexpr int kBoneRegisters = 3;
    const bool seen = std::any_of(bone_of.begin(), bone_of.end(), [](int16_t b) { return b >= 0; });
    for (int r = 0; r < 192; r++) {
        const int bone = seen ? bone_of[size_t(r)] : r < skin.palette ? -1 : (r - skin.palette) / kBoneRegisters;
        if (bone < 0 || size_t(bone) >= w.bones.size()) continue;
        for (size_t side = 0; side < 2; side++) out->wounds[size_t(r)][side] = std::clamp(w.bones[size_t(bone)][side] * w.opacity, 0.0f, 1.0f);
    }
    // the shader made from it differs from the plain one, and by the normal's type
    constexpr uint64_t kWoundSalt = 0xB100D;
    const uint32_t shape[] = {uint32_t(skin.normal), skin.normal < 0 ? 0 : vs.inputs[size_t(skin.normal)].type};
    out->hash = Hash(shape, sizeof(shape), Hash(vs.program.data(), vs.program.size() * 4) ^ kWoundSalt) | 1;
    return out;
}

void WoundPass::Simple(uint32_t method, uint32_t v) {
    simple_.push_back({method, s_.simple[method >> 2]});
    s_.simple[method >> 2] = v;
    MarkSimple(method >> 2);
}

WoundPass::WoundPass(State& s, const Wounds& w, const std::array<int16_t, 192>& bone_of) : s_(s) {
    constexpr uint32_t kRgb = 0x00010101;
    // over what the character's own draw left in the depth buffer, so only after one that wrote there
    if (!(s.vs_handle & 1) || !s.vs || s.vs->program.empty() || !s.vs->wounds.empty()) return;
    if (!s.rs[kRsZEnable] || !s.simple[kMZWriteEnable >> 2] || !(s.simple[kMColorWriteEnable >> 2] & kRgb)) return;
    auto shader = WoundShader(*s.vs, w, bone_of);
    if (!shader || std::none_of(shader->wounds.begin(), shader->wounds.end(), [](const auto& v) { return v[0] > 0 || v[1] > 0; })) return;
    drawn_ = true;
    rs_ = s.rs, tss_ = s.tss, textures_ = s.textures, vs_ = s.vs, ps_ = s.ps;

    s.vs = std::move(shader);
    s.ps = nullptr;
    s.textures = {w.texture, 0, 0, 0};
    // the texture on the lit colour, its alpha on the wound
    constexpr uint32_t kDisable = 1, kModulate = 4, kDiffuse = 0, kCurrent = 1, kTexture = 2, kWrap = 1;
    auto& t = s.tss[0];
    t[kTssColorOp] = t[kTssAlphaOp] = kModulate;
    t[kTssColorArg1] = t[kTssAlphaArg1] = kTexture;
    t[kTssColorArg2] = t[kTssAlphaArg2] = kDiffuse;
    t[kTssResultArg] = kCurrent;
    t[kTssAddressU] = t[kTssAddressV] = kWrap;
    t[kTssAlphaKill] = t[kTssColorKeyOp] = t[kTssColorSign] = 0;
    s.tss[1][kTssColorOp] = s.tss[1][kTssAlphaOp] = kDisable;
    s.rs[kRsSpecularEnable] = 0;

    Simple(kMBlendEnable, 1);
    Simple(kMSrcBlend, 0x302);   // D3DBLEND_SRCALPHA
    Simple(kMDestBlend, 0x303);  // D3DBLEND_INVSRCALPHA
    Simple(kMBlendOp, 0x8006);   // D3DBLENDOP_ADD
    Simple(kMAlphaTestEnable, 0);
    Simple(kMZWriteEnable, 0);
    Simple(kMZFunc, 0x202);      // D3DCMP_EQUAL
    Simple(kMStencilWriteMask, 0);
    Simple(kMCountEnable, 0);    // the title counts its own pixels
    Simple(kMColorWriteEnable, s.simple[kMColorWriteEnable >> 2] & kRgb);
}

WoundPass::~WoundPass() {
    if (!drawn_) return;
    for (const auto& [method, v] : simple_) {
        s_.simple[method >> 2] = v;
        MarkSimple(method >> 2);
    }
    s_.rs = rs_, s_.tss = tss_, s_.textures = textures_, s_.vs = std::move(vs_), s_.ps = std::move(ps_);
}

}  // namespace gpu
