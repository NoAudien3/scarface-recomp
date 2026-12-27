// Blood on wounded characters' clothes and skin. The game keeps a front and a back wound for every bone, as its
// PlayStation 2 release does, and its character materials name a blood texture, but the Xbox release never draws
// them. These hooks tell the renderer what is drawn, and it adds the blood (gpu/wounds.h).
#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "gpu/wounds.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"

X86_EXTERN_FUNC(__imp__sub_00293080);
X86_EXTERN_FUNC(__imp__sub_00267FC0);
X86_EXTERN_FUNC(__imp__sub_0026AB40);

namespace {

constexpr uint32_t kCharacterShaderVtable = 0x3DB96C;
constexpr uint32_t kTextureParameters = 0x462CB8;  // d3dCharacterShader's {four letters, setter} table
constexpr uint32_t kSceneFading = 0x4BD4C0, kSceneFade = 0x4BD4C4;  // a fade in place of the materials' own
constexpr uint32_t kMaxBones = 64;

// PrimGroupSkinnedOptimized
constexpr uint32_t kGroupBones = 0x50, kGroupPalette = 0x54;
// BoneMatrixList: a byte per bone, 0 to 255
constexpr uint32_t kBonesFront = 0x14, kBonesBack = 0x18, kBonesCount = 0x1C;
// MatrixPaletteList: the bones the group's vertices use
constexpr uint32_t kPaletteBegin = 0x08, kPaletteEnd = 0x0C;
// d3dCharacterShader
constexpr uint32_t kShaderFade = 0x38, kShaderTextures[2] = {0x84, 0x80};
constexpr uint32_t kTextureObjectBytes = 0xF8;

gpu::Wounds g_wounds;      // of the group being displayed
bool g_displaying = false;

bool Readable(uint32_t va, uint32_t bytes) {
    return va >= 0x10000 && va + bytes > va && mem::IsCommitted(va) && mem::IsCommitted(va + bytes - 1);
}
uint32_t Read(uint8_t* base, uint32_t va) { return Readable(va, 4) ? X86_MEM32(va) : 0; }

// the wounds of a group's bones; false when it has none
bool ReadWounds(uint8_t* base, uint32_t group) {
    g_wounds = {};
    const uint32_t bones = Read(base, group + kGroupBones), palette = Read(base, group + kGroupPalette);
    if (!bones || !palette) return false;
    const uint32_t begin = Read(base, palette + kPaletteBegin), end = Read(base, palette + kPaletteEnd);
    const uint32_t front = Read(base, bones + kBonesFront), back = Read(base, bones + kBonesBack), total = Read(base, bones + kBonesCount);
    if (end <= begin || (end - begin) / 4 > kMaxBones || !total || total > 0x400) return false;
    if (!Readable(begin, end - begin) || !Readable(front, total) || !Readable(back, total)) return false;
    bool any = false;
    for (uint32_t p = begin; p < end; p += 4) {
        const uint32_t bone = X86_MEM32(p);
        const uint8_t f = bone < total ? X86_MEM8(front + bone) : 0, b = bone < total ? X86_MEM8(back + bone) : 0;
        g_wounds.bones.push_back({f / 255.0f, b / 255.0f});
        any |= f || b;
    }
    if (any) LOG_FIRST(4, "blood: a wounded character, %u of %u bones in this part", (end - begin) / 4, total);
    return any;
}

// where the material keeps its blood texture: the field its TTEX setter writes
uint32_t BloodField(uint8_t* base) {
    static uint32_t field = 0;
    if (field) return field;
    field = kShaderTextures[0];
    for (uint32_t p = kTextureParameters; p < kTextureParameters + 0x40 && Readable(p, 8); p += 4) {
        if (X86_MEM32(p) != 0x58455454) continue;  // TTEX
        const uint32_t setter = X86_MEM32(p + 4);
        if (!Readable(setter, 0x80)) break;
        uint32_t uses[2] = {};
        for (uint32_t i = 0; i < 0x7C; i++)
            for (int n = 0; n < 2; n++) uses[n] += X86_MEM32(setter + i) == kShaderTextures[n];
        if (!uses[0] && uses[1]) field = kShaderTextures[1];
        break;
    }
    LOGI("blood: the texture is the material's field %X", field);
    return field;
}

bool IsTexture(uint8_t* base, uint32_t header) {
    if (!Readable(header, 20)) return false;
    const uint32_t common = X86_MEM32(header), format = X86_MEM32(header + 12);
    return (common & 0xFE870000) == 0x40000 && (common & 0xFFFF) && X86_MEM32(header + 4) && (format & 0xF4) == 0x20 &&
           ((format >> 16) & 0xF);
}

// the Direct3D texture of a d3dTexture object: through one of its pointers, else in the object
uint32_t Direct3DTexture(uint8_t* base, uint32_t object) {
    if (!Readable(object, kTextureObjectBytes)) return 0;
    for (uint32_t at : {0x14u, 0x18u, 0x10u})
        if (const uint32_t p = X86_MEM32(object + at); !(p & 3) && IsTexture(base, p)) return p;
    for (uint32_t at = 0x1C; at + 20 <= kTextureObjectBytes; at += 4) {
        if (IsTexture(base, object + at)) return object + at;
        if (const uint32_t p = X86_MEM32(object + at); !(p & 3) && IsTexture(base, p)) return p;
    }
    return 0;
}

// for a material without a blood texture: dark red splashes, whose edges meet so that it tiles
uint32_t SplashTexture() {
    static uint32_t header = 0;
    if (header) return header;
    constexpr uint32_t kSize = 128, kFormat = 0x06;  // D3DFMT_A8R8G8B8, swizzled
    const uint32_t data = mem::AllocContiguous(kSize * kSize * 4, 0, 0x7FFFFFFF, 0x1000);
    if (!data) return 0;
    uint8_t* base = mem::Base();
    float cover[kSize][kSize] = {};
    uint32_t seed = 7;
    auto random = [&] { return float((seed = seed * 1103515245 + 12345) >> 16 & 0x7FFF) / 0x7FFF; };
    for (int drop = 0; drop < 90; drop++) {
        const float x = random() * kSize, y = random() * kSize, r = 2 + 15 * std::pow(random(), 3.0f);
        for (int py = int(y - r) - 1; py <= int(y + r) + 1; py++)
            for (int px = int(x - r) - 1; px <= int(x + r) + 1; px++) {
                const float inside = std::clamp((r - std::hypot(px - x, py - y)) * 0.6f, 0.0f, 1.0f);
                float& c = cover[uint32_t(py) % kSize][uint32_t(px) % kSize];
                c = std::max(c, inside);
            }
    }
    for (uint32_t y = 0; y < kSize; y++)
        for (uint32_t x = 0; x < kSize; x++) {
            uint32_t at = 0;
            for (uint32_t b = 0; b < 7; b++) at |= ((x >> b) & 1) << (b * 2) | ((y >> b) & 1) << (b * 2 + 1);
            const uint32_t red = 72 + uint32_t(random() * 24), alpha = uint32_t(cover[y][x] * 235);
            X86_MEM32(data + at * 4) = alpha << 24 | red << 16 | 0x0404;
        }
    header = mem::AllocSystem(20);
    const uint32_t words[5] = {0x40001, mem::PhysicalFromVirtual(data), 0, kFormat << 8 | 0x20 | 1 << 16 | 7 << 20 | 7 << 24, 0};
    for (uint32_t i = 0; i < 5; i++) X86_MEM32(header + i * 4) = words[i];
    return header;
}

float Opacity(uint8_t* base, uint32_t material) {
    float fade = float(X86_MEM32(material + kShaderFade)) / 255;
    if (X86_MEM8(kSceneFading)) std::memcpy(&fade, base + kSceneFade, 4);
    return std::isfinite(fade) ? 1 - std::clamp(fade, 0.0f, 1.0f) : 1;
}

}  // namespace

// PrimGroupSkinnedOptimized::Display
X86_FUNC(sub_00293080) {
    g_displaying = ReadWounds(base, ctx.ecx);
    if (g_displaying) d3d::ForgetBones();
    __imp__sub_00293080(ctx, base);
    g_displaying = false;
}

// d3dExtHardwareSkinning: loads the matrix of palette entry [esp+4]
X86_FUNC(sub_00267FC0) {
    if (!g_displaying) return __imp__sub_00267FC0(ctx, base);
    const uint32_t bone = X86_MEM32(ctx.esp + 4);
    d3d::SetBone(bone < kMaxBones ? int(bone) : -1);
    __imp__sub_00267FC0(ctx, base);
    d3d::SetBone(-1);
}

// d3dExtHardwareSkinning: draws the buffer [esp+8] with the material [esp+4]
X86_FUNC(sub_0026AB40) {
    const uint32_t material = X86_MEM32(ctx.esp + 4);
    if (!g_displaying || Read(base, material) != kCharacterShaderVtable) return __imp__sub_0026AB40(ctx, base);
    const uint32_t object = Read(base, material + BloodField(base));
    g_wounds.texture = Direct3DTexture(base, object);
    LOG_FIRST(4, "blood: material %08X, texture object %08X, Direct3D texture %08X, format %08X", material, object, g_wounds.texture,
              g_wounds.texture ? X86_MEM32(g_wounds.texture + 12) : 0);
    if (!g_wounds.texture) g_wounds.texture = SplashTexture();
    g_wounds.opacity = Opacity(base, material);
    d3d::SetWounds(&g_wounds);
    __imp__sub_0026AB40(ctx, base);
    d3d::SetWounds(nullptr);
}
