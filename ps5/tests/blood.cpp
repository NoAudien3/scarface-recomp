// src/game/blood.cpp on a made up character in guest memory, laid out as the game's classes are
#include <cstdio>
#include <cstdlib>

#include "../../src/game/blood.cpp"

static uint8_t* g_mem;
static std::vector<int> g_loaded;
static int g_drawn = 0, g_forgot = 0, g_failed = 0;
static gpu::Wounds g_got;
static uint32_t g_group, g_material;

void d3d::ForgetBones() { g_forgot++; }
void d3d::SetBone(int bone) { g_loaded.push_back(bone); }
void d3d::SetWounds(const gpu::Wounds* w) {
    if (w) g_got = *w, g_drawn++;
}

static void Put(uint32_t va, uint32_t v) { std::memcpy(g_mem + va, &v, 4); }
static void Check(bool ok, const char* what) {
    if (!ok) std::printf("FAILED %s\n", what), g_failed++;
}

static void Call(X86Context& ctx, void (*f)(X86Context& __restrict, uint8_t*), uint32_t a, uint32_t b) {
    ctx.esp -= 12;
    Put(ctx.esp + 4, a), Put(ctx.esp + 8, b);
    f(ctx, g_mem);
    ctx.esp += 12;
}
X86_FUNC(__imp__sub_00267FC0) {}
X86_FUNC(__imp__sub_0026AB40) {}
X86_FUNC(__imp__sub_00293080) {
    for (uint32_t i = 0; i < 3; i++) Call(ctx, sub_00267FC0, i, 0);
    Call(ctx, sub_0026AB40, g_material, 0);
}

static void Display() {
    static X86Context ctx{};
    ctx.esp = mem::AllocStack(0x10000) - 0x100;
    ctx.ecx = g_group;
    g_loaded.clear(), g_drawn = g_forgot = 0, g_got = {};
    sub_00293080(ctx, g_mem);
}

int main() {
    if (!mem::Init() || !mem::Commit(0x10000, 0x4F0000)) return 2;
    g_mem = mem::Base();
    auto alloc = [](uint32_t n) { return mem::AllocSystem(n); };
    g_group = alloc(0x58), g_material = alloc(0x88);
    const uint32_t bones = alloc(40), palette = alloc(20), list = alloc(12), front = alloc(8), back = alloc(8);
    const uint32_t object = alloc(0xF8), texture = alloc(20), decoy = alloc(20);
    Put(g_group + 0x50, bones), Put(g_group + 0x54, palette);
    Put(palette + 8, list), Put(palette + 12, list + 12);
    Put(list, 4), Put(list + 4, 1), Put(list + 8, 99);  // the last one is no bone
    Put(bones + 0x14, front), Put(bones + 0x18, back), Put(bones + 0x1C, 6);
    Put(g_material, 0x3DB96C), Put(g_material + 0x84, object), Put(object, 0x3D9444);
    const uint32_t words[5] = {0x01040001, 0x100000, 0, 0x66810C29, 0};  // DXT1, 64 x 256, with a border colour bit
    for (uint32_t i = 0; i < 5; i++) Put(texture + i * 4, words[i]), Put(decoy + i * 4, i ? words[i] : 0x50001);
    Put(object + 0x14, decoy), Put(object + 0x18, texture);

    Display();
    Check(!g_drawn && g_loaded.empty() && !g_forgot, "an unhurt character is left alone");
    g_mem[front + 4] = 255, g_mem[back + 1] = 51;
    Display();
    Check(g_drawn == 1 && g_forgot == 1 && g_loaded == std::vector<int>{0, -1, 1, -1, 2, -1}, "bones are followed");
    Check(g_got.bones == std::vector<std::array<float, 2>>{{1, 0}, {0, 0.2f}, {0, 0}}, "wounds by palette entry");
    Check(g_got.texture == texture && g_got.opacity == 1, "the material's texture");
    Put(g_material + 0x38, 51);
    Display();
    Check(std::abs(g_got.opacity - 0.8f) < 1e-6f, "the material's fade");
    g_mem[0x4BD4C0] = 1;
    const float half = 0.5f;
    std::memcpy(g_mem + 0x4BD4C4, &half, 4);
    Display();
    Check(g_got.opacity == 0.5f, "the scene's fade");
    Put(g_material + 0x84, 0);
    Display();
    Check(g_drawn == 1 && IsTexture(g_mem, g_got.texture), "a material without a texture gets splashes");
    Put(g_material, 0x3D94BC);
    Display();
    Check(!g_drawn, "other materials are left alone");
    Put(g_group + 0x50, 0xCCCCCCCC);
    Display();
    Check(!g_drawn, "a bad pointer is left alone");
    if (!g_failed) std::puts("blood tests passed");
    std::fflush(stdout);
    std::_Exit(g_failed != 0);
}
