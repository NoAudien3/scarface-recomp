// How far the game draws. Every renderable has elements (its levels of detail, or its one model), each drawn between a
// nearest and a farthest distance from the camera; the setter below gives them, from the map's packages and from the makers
// of characters, vehicles and props. app::Settings::view_distance stretches them.
#include <cmath>
#include <cstring>

#include "app/app.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/memory.h"

X86_EXTERN_FUNC(__imp__sub_00056090);
X86_EXTERN_FUNC(__imp__sub_00058830);

namespace {

constexpr float kAlways = 5000.0f;  // the map gives 10000 to what is never too far
constexpr uint32_t kMark = 0x5A, kMarkBits = 0xFF;  // the last bits of a distance already stretched: one renderable may copy another's

thread_local bool g_zone = false;

float AsFloat(uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }
uint32_t AsBits(float f) { uint32_t v; std::memcpy(&v, &f, 4); return v; }
bool Distance(uint32_t v) { float f = AsFloat(v); return !v || (f >= 0.01f && f <= 100000.0f); }
bool Index(uint32_t v) { return v < 64 || v == 0xFFFFFFFFu; }

}  // namespace

// The map's packages: an entry that begins at a distance is a stand-in for something that is left out from there on
X86_FUNC(sub_00056090) {
    g_zone = true;
    __imp__sub_00056090(ctx, base);
    g_zone = false;
}

// A renderable's (element, nearest, farthest, band it fades over). Only what looks like that is touched.
X86_FUNC(sub_00058830) {
    static uint32_t seen = 0, stretched = 0, odd = 0;
    const float by = app::Get().view_distance;
    const uint32_t args = ctx.esp + 4;
    if (by > 1 && mem::IsCommitted(args) && mem::IsCommitted(args + 15)) {
        const uint32_t element = X86_MEM32(args), from = X86_MEM32(args + 4), to = X86_MEM32(args + 8), fade = X86_MEM32(args + 12);
        const float nearest = AsFloat(from), farthest = AsFloat(to);
        const bool sound = Index(element) && Distance(from) && Distance(to) && Distance(fade) && farthest >= 1 && farthest > nearest;
        odd += !sound;
        if (sound && farthest < kAlways && (to & kMarkBits) != kMark && !(g_zone && nearest > 0)) {
            X86_MEM32(args + 8) = (AsBits(farthest * by) & ~kMarkBits) | kMark;
            // a less detailed model takes over where the better one now ends
            if (nearest > 0) X86_MEM32(args + 4) = AsBits(nearest * by);
            stretched++;
        }
        if (++seen <= 12 || seen % 5000 == 0)
            LOGI("view: %u set, %u stretched, %u unlike distances; now %08X %.1f to %.1f, fade %.1f%s", seen, stretched, odd, element, nearest, farthest,
                 AsFloat(fade), g_zone ? ", map" : "");
    }
    __imp__sub_00058830(ctx, base);
}
