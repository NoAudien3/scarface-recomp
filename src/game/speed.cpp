// What the game changes by a fixed amount each frame, for the 60 fps mode: the original ran these at 30. ps5/speed.py
// has the animations' part. The same places are corrected in the PC version by Scarface.FusionFix.
#include <algorithm>
#include <chrono>

#include "app/app.h"
#include "cpu/x86_ops.h"
#include "kernel/memory.h"

X86_EXTERN_FUNC(__imp__sub_00177180);
X86_EXTERN_FUNC(__imp__sub_001ECBF0);

namespace {

constexpr float kOriginalFps = 30.0f;
// RageState: how much the meter loses a frame in rage, and while nothing happens
constexpr uint32_t kRageActive = 0x44, kRageIdle = 0x48;
// MortarObject: the force that carries the shell up. FlowTime: the frame's seconds
constexpr uint32_t kMortarLift = 0x140, kFlowSeconds = 0x0C;

float& Float(uint8_t* base, uint32_t va) { return *reinterpret_cast<float*>(base + va); }

}  // namespace

// The rage meter's step. Real time counts: rage slows the game's own clock, but the original's step did not follow it.
X86_FUNC(sub_00177180) {
    using clock = std::chrono::steady_clock;
    static clock::time_point last;
    const clock::time_point now = clock::now();
    const float frames = std::chrono::duration<float>(now - last).count() * kOriginalFps;
    last = now;
    const uint32_t rage = ctx.ecx;
    if (!app::Get().experimental_60fps || !mem::IsCommitted(rage + kRageActive) || !mem::IsCommitted(rage + kRageIdle + 3)) {
        __imp__sub_00177180(ctx, base);
        return;
    }
    const float active = Float(base, rage + kRageActive), idle = Float(base, rage + kRageIdle);
    const float share = std::min(frames, 1.0f);  // after a pause, one frame's step
    Float(base, rage + kRageActive) = active * share;
    Float(base, rage + kRageIdle) = idle * share;
    __imp__sub_00177180(ctx, base);
    Float(base, rage + kRageActive) = active;
    Float(base, rage + kRageIdle) = idle;
}

// The mortar shell's update takes a fixed part of its lift away each frame
X86_FUNC(sub_001ECBF0) {
    const uint32_t shell = ctx.ecx, time = X86_MEM32(ctx.esp + 4);
    const bool on = app::Get().experimental_60fps && mem::IsCommitted(shell) && mem::IsCommitted(shell + kMortarLift + 3) &&
                    mem::IsCommitted(time + kFlowSeconds + 3);
    const uint32_t kind = on ? X86_MEM32(shell) : 0;
    const float before = on ? Float(base, shell + kMortarLift) : 0, share = on ? Float(base, time + kFlowSeconds) * kOriginalFps : 0;
    __imp__sub_001ECBF0(ctx, base);
    // it may have exploded, and be gone
    if (!on || !(share >= 0 && share <= 1) || !mem::IsCommitted(shell) || X86_MEM32(shell) != kind) return;
    float& lift = Float(base, shell + kMortarLift);
    lift = before - (before - lift) * share;
}
