// src/game/view.cpp on made up calls
#include <cstdio>

#include "../../src/game/view.cpp"

static app::Settings g_settings;
app::Settings& app::Get() { return g_settings; }
static uint32_t g_got[4];
static bool g_in_zone = false;

X86_FUNC(__imp__sub_00058830) { for (uint32_t i = 0; i < 4; i++) g_got[i] = X86_MEM32(ctx.esp + 4 + i * 4); }
X86_FUNC(__imp__sub_00056090) { sub_00058830(ctx, base); }

int main() {
    if (!mem::Init()) return 2;
    uint8_t* base = mem::Base();
    static X86Context ctx{};
    ctx.esp = mem::AllocStack(0x10000) - 0x100;
    int failed = 0;
    auto expect = [&](const char* what, uint32_t a, uint32_t b, uint32_t c, uint32_t d, float from, float to, bool zone = false) {
        const uint32_t in[4] = {a, b, c, d};
        for (uint32_t i = 0; i < 4; i++) X86_MEM32(ctx.esp + 4 + i * 4) = in[i];
        (zone ? sub_00056090 : sub_00058830)(ctx, base);
        bool ok = g_got[0] == a && g_got[3] == d && std::abs(AsFloat(g_got[1]) - from) < 0.01f && std::abs(AsFloat(g_got[2]) - to) < to * 0.001f + 0.001f;
        if (!ok) std::printf("FAILED %s: %.2f to %.2f\n", what, AsFloat(g_got[1]), AsFloat(g_got[2])), failed++;
    };
    const uint32_t f0 = 0, f10 = AsBits(10), f30 = AsBits(30), f100 = AsBits(100), all = AsBits(10000);
    expect("the original distance", 0, f0, f100, f10, 0, 100);
    g_settings.view_distance = 1.5f;
    expect("a model", 0, f0, f100, f10, 0, 150);
    expect("copied from another", 0, f0, g_got[2], f10, 0, 150);
    expect("the better model", 0, f0, f30, f10, 0, 45), expect("the one after it", 1, f30, f100, f10, 45, 150);
    expect("always drawn", 0, f0, all, f10, 0, 10000);
    expect("of the map", 0, f0, f100, f10, 0, 150, true), expect("a stand-in of the map", 0, f30, f100, f10, 30, 100, true);
    expect("not distances", 0x80012345, f0, f100, f10, 0, 100), expect("the wrong way round", 0, f100, f30, f10, 100, 30);
    if (!failed) std::puts("view tests passed");
    return failed;
}
