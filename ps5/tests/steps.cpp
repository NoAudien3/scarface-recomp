// src/game/speed.cpp on made up objects in guest memory
#include <cmath>
#include <cstdio>
#include <thread>

#include "../../src/game/speed.cpp"

static app::Settings g_settings;
app::Settings& app::Get() { return g_settings; }
static float g_rage = 0;

X86_FUNC(__imp__sub_00177180) { g_rage -= Float(base, ctx.ecx + kRageActive); }
X86_FUNC(__imp__sub_001ECBF0) { Float(base, ctx.ecx + kMortarLift) -= 2; }

int main() {
    if (!mem::Init()) return 2;
    uint8_t* base = mem::Base();
    static X86Context ctx{};
    ctx.esp = mem::AllocStack(0x10000) - 0x100;
    ctx.ecx = mem::AllocSystem(0x200);
    const uint32_t time = mem::AllocSystem(16);
    X86_MEM32(ctx.esp + 4) = time;
    Float(base, time + kFlowSeconds) = 1 / 60.0f;
    int failed = 0;
    auto check = [&](bool ok, const char* what) { if (!ok) std::printf("FAILED %s\n", what), failed++; };
    for (bool fast : {false, true}) {
        g_settings.experimental_60fps = fast;
        Float(base, ctx.ecx + kRageActive) = 3;
        sub_00177180(ctx, base);
        g_rage = 0;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 20; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10)), sub_00177180(ctx, base);
        float frames = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count() * 30;
        check(std::abs(-g_rage / 3 - (fast ? frames : 20)) < 0.3f, "the rage meter follows time at 60 fps, frames at 30");
        check(Float(base, ctx.ecx + kRageActive) == 3, "the rate is put back");
        Float(base, ctx.ecx + kMortarLift) = 10;
        sub_001ECBF0(ctx, base);
        check(std::abs(Float(base, ctx.ecx + kMortarLift) - (fast ? 9 : 8)) < 1e-4f, "the mortar's lift");
    }
    if (!failed) std::puts("step tests passed");
    return failed != 0;
}
