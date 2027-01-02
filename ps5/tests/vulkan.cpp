// The Vulkan renderer against the harness's CPU renderer: each scene is drawn by both into surfaces in guest memory
// and compared, then features the CPU renderer lacks are checked by the pixels they must leave.
// vulkan [out folder]: pictures of every scene. Run with XBE_VK_OFFSCREEN=1 XBE_VK_DEBUG=2 XBE_RENDER_SCALE=1.
#include "../vulkan.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>

#include <unistd.h>

#include "app/app.h"
#include "gpu/backend.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "gpu/wounds.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "reference_renderer.h"

namespace kernel { uint8_t* g_base = nullptr; }  // boot.cpp's, which this test does without

using namespace gpu;
using kernel::R32;
using kernel::W32;

static constexpr uint32_t kW = 320, kH = 240;
static std::unique_ptr<Backend> g_vk;
static std::string g_out;
static int g_failed = 0;
static float g_scale = 1;

static uint32_t Alloc(uint32_t bytes) { return mem::AllocContiguous(bytes, 0, 0x7FFFFFFF, 0x1000); }
template <class T>
static T* At(uint32_t va) { return static_cast<T*>(kernel::HostPtr(va)); }

static uint32_t Header(uint32_t common, uint32_t data, uint32_t format, uint32_t size) {
    uint32_t h = mem::AllocSystem(20);
    W32(h, common), W32(h + 4, mem::PhysicalFromVirtual(data)), W32(h + 8, 0), W32(h + 12, format), W32(h + 16, size);
    return h;
}
// a linear one: 0x12 A8R8G8B8, 0x2E D24S8
static uint32_t Linear(uint32_t common, uint32_t format, uint32_t w, uint32_t h, uint32_t data = 0) {
    uint32_t pitch = (w * 4 + 63) & ~63u;
    if (!data) data = Alloc(pitch * h), std::memset(At<char>(data), 0, pitch * h);
    return Header(common, data, format << 8 | 0x20, (w - 1) | (h - 1) << 12 | (pitch / 64 - 1) << 24);
}
static Surface SurfaceAt(uint32_t header) {
    Surface s;
    s.header = header, s.data = R32(header + 4), s.format = R32(header + 12), s.size = R32(header + 16);
    return s;
}
static uint32_t Log2(uint32_t v) { return uint32_t(__builtin_ctz(v)); }
// power of two, swizzled or compressed; dims 2 or 3
static uint32_t Texture(uint32_t format, uint32_t w, uint32_t h, uint32_t levels, const std::vector<uint8_t>& bytes, bool cube = false,
                        uint32_t d = 1) {
    uint32_t data = Alloc(uint32_t(bytes.size()));
    std::memcpy(At<char>(data), bytes.data(), bytes.size());
    return Header(0x40001, data, format << 8 | (d > 1 ? 3 : 2) << 4 | (cube ? 4 : 0) | levels << 16 | Log2(w) << 20 | Log2(h) << 24 | Log2(d) << 28, 0);
}
static std::vector<uint8_t> Noise(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    for (auto& b : v) seed = seed * 1103515245 + 12345, b = uint8_t(seed >> 16);
    return v;
}
static uint32_t F(float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    return u;
}

struct Buffer {
    uint32_t header, data;
};
static Buffer Vertices(const void* p, size_t n) {
    uint32_t d = Alloc(uint32_t(n));
    std::memcpy(At<char>(d), p, n);
    return {Header(0x00001, d, 0, 0), d};
}

static State Defaults(uint32_t color, uint32_t depth) {
    State s;
    s.rt = SurfaceAt(color), s.zs = SurfaceAt(depth);
    s.viewport = {0, 0, kW, kH, 0, 1};
    auto simple = [&](uint32_t m, uint32_t v) { s.simple[m >> 2] = v; };
    simple(kMColorWriteEnable, 0x01010101), simple(kMZFunc, 0x203), simple(kMAlphaFunc, 0x207), simple(kMStencilFunc, 0x207);
    simple(kMStencilMask, 0xFF), simple(kMStencilWriteMask, 0xFF), simple(kMSrcBlend, 1), simple(kMDestBlend, 0), simple(kMBlendOp, 0x8006);
    simple(kMStencilZFail, 0x1E00), simple(kMStencilPass, 0x1E00), simple(kMShadeMode, 0x1D01);
    s.rs[kRsStencilFail] = 0x1E00, s.rs[kRsFillMode] = 0x1B02, s.rs[kRsFrontFace] = 0x900, s.rs[kRsShadowFunc] = 0x201;
    for (int i = 0; i < 4; i++) {
        auto& t = s.tss[size_t(i)];
        t[kTssAddressU] = t[kTssAddressV] = t[kTssAddressW] = 1, t[kTssMagFilter] = t[kTssMinFilter] = 1, t[kTssMaxAnisotropy] = 1;
        t[kTssColorOp] = t[kTssAlphaOp] = i ? 1 : 4;
        t[kTssColorArg1] = t[kTssAlphaArg1] = 2, t[kTssColorArg2] = t[kTssAlphaArg2] = t[kTssColorArg0] = t[kTssAlphaArg0] = 1;
        t[kTssResultArg] = 1, t[kTssTexCoordIndex] = uint32_t(i);
    }
    for (size_t m : {2, 3, 16, 17, 18, 19, 256})
        for (int i = 0; i < 4; i++) s.transforms[m][size_t(i * 5)] = 1;
    return s;
}

struct Pixels {
    std::vector<uint32_t> px;  // ARGB
    uint32_t At(uint32_t x, uint32_t y) const { return px[y * kW + x]; }
};
static Pixels Read(const Surface& s) {
    Pixels p;
    uint32_t va = mem::VirtualFromPhysical(s.data), pitch = (kW * 4 + 63) & ~63u;
    for (uint32_t y = 0; y < kH; y++)
        for (uint32_t x = 0; x < kW; x++) p.px.push_back(R32(va + y * pitch + x * 4));
    return p;
}
static void Save(const std::string& name, const Pixels& p) {
    if (g_out.empty()) return;
    std::ofstream f(g_out + "/" + name + ".ppm", std::ios::binary);
    f << "P6 " << kW << " " << kH << " 255\n";
    for (uint32_t c : p.px) f.put(char(c >> 16)).put(char(c >> 8)).put(char(c));
}
static void Report(const char* name, bool ok, const char* fmt = "", double a = 0, double b = 0) {
    std::printf("%-6s %-22s ", ok ? "ok" : "FAILED", name);
    std::printf(fmt, a, b);
    std::printf("\n");
    g_failed += !ok;
}

struct Scene {
    State s;
    std::vector<Buffer> keep;
    std::function<void(uint32_t flags, uint32_t color, float z, uint32_t stencil)> clear;
    std::function<void(uint32_t prim, uint32_t start, uint32_t count, const uint16_t* indices)> draw;
    std::function<void(Surface from, Surface to)> copy;
    void Stream(const void* p, size_t n, uint32_t stride) {
        keep.push_back(Vertices(p, n));
        s.streams[0] = {keep.back().header, stride};
    }
    void Simple(uint32_t m, uint32_t v) { s.simple[m >> 2] = v; }
};

// far: most pixels, in parts per thousand, that may differ by over 6 in 255: edges, where the two fill rules part
static void Compare(const char* name, const std::function<void(Scene&)>& scene, double far = 6) {
    static uint32_t depth[2] = {Linear(0x50001, 0x2E, kW, kH), Linear(0x50001, 0x2E, kW, kH)};
    Pixels got[2];
    uint32_t drawn = 0;
    for (int cpu = 0; cpu < 2; cpu++) {
        uint32_t color = Linear(0x50001, 0x12, kW, kH);
        Scene c;
        c.s = Defaults(color, depth[cpu]);
        if (cpu) {
            reference::BeginFrame();
            c.clear = [&](uint32_t f, uint32_t col, float z, uint32_t st) { reference::Clear(c.s, 0, nullptr, f, col, z, st); };
            c.draw = [&](uint32_t p, uint32_t st, uint32_t n, const uint16_t* i) { reference::Draw(c.s, p, st, n, reinterpret_cast<const uint8_t*>(i)); };
            c.copy = [&](Surface a, Surface b) { reference::Copy(a, b, 0, 0, 0); };
        } else {
            c.clear = [&](uint32_t f, uint32_t col, float z, uint32_t st) { g_vk->Clear(c.s, 0, nullptr, f, col, z, st); };
            c.draw = [&](uint32_t p, uint32_t st, uint32_t n, const uint16_t* i) { g_vk->Draw(c.s, p, st, n, reinterpret_cast<const uint8_t*>(i)); };
            c.copy = [&](Surface a, Surface b) { g_vk->Copy(a, b, 0, 0, 0, 1, 1); };
        }
        c.clear(0xF3, 0xFF204060, 1, 0);
        scene(c);
        Surface out = SurfaceAt(color);
        if (!cpu) g_vk->Sync(mem::VirtualFromPhysical(out.data), 0);
        got[cpu] = Read(out);
        Save(std::string(name) + (cpu ? "_cpu" : "_vk"), got[cpu]);
        if (!cpu) g_vk->Present(out);
    }
    uint32_t differ = 0;
    double sum = 0;
    for (size_t i = 0; i < got[0].px.size(); i++) {
        int worst = 0;
        for (int b = 0; b < 32; b += 8) worst = std::max(worst, std::abs(int(got[0].px[i] >> b & 255) - int(got[1].px[i] >> b & 255)));
        differ += worst > 6, sum += worst;
        drawn += (got[1].px[i] & 0xFFFFFF) != 0x204060;
    }
    double n = double(got[0].px.size());
    if (g_scale != 1) far = std::max(far, 25.0);  // drawn finer and shrunk: every edge is a blend
    Report(name, differ / n * 1000 <= far && drawn > n / 50, "%.2f per mille differ, mean %.3f", differ / n * 1000, sum / n);
}

struct Tl {  // XYZRHW DIFFUSE TEX1
    float x, y, z, rhw;
    uint32_t color;
    float u, v;
};
constexpr uint32_t kTlFvf = 0x4 | 0x40 | 0x100;
struct Lv {  // XYZ DIFFUSE TEX1
    float x, y, z;
    uint32_t color;
    float u, v;
};
constexpr uint32_t kLvFvf = 0x2 | 0x40 | 0x100;

static void Quad(Scene& c, float x0, float y0, float x1, float y1, float z, uint32_t color, float u1 = 1, float v1 = 1, float w0 = 1, float w1 = 1) {
    const Tl v[4] = {{x0, y0, z, 1 / w0, color, 0, 0}, {x1, y0, z, 1 / w1, color, u1, 0}, {x1, y1, z, 1 / w1, color, u1, v1}, {x0, y1, z, 1 / w0, color, 0, v1}};
    c.Stream(v, sizeof v, sizeof(Tl));
    c.s.vs_handle = kTlFvf;
    c.draw(8, 0, 4, nullptr);  // D3DPT_QUADLIST
}

// vertex program instructions, by field
struct Asm {
    std::vector<uint32_t> p;
    struct Src {
        uint32_t mux, reg, swizzle = 0x1B, neg = 0;  // x y z w, two bits each from the top
    };
    static Src R(uint32_t n, uint32_t sw = 0x1B) { return {1, n, sw}; }
    static Src In(uint32_t n, uint32_t sw = 0x1B) { return {2, n, sw}; }
    static Src C(uint32_t n, uint32_t sw = 0x1B) { return {3, n, sw}; }
    void Op(uint32_t mac, uint32_t ilu, Src a, Src b, Src c, int out, uint32_t omask, int temp = -1, uint32_t tmask = 0) {
        uint32_t t[4] = {};
        auto put = [&](int sub, int bit, uint32_t v) { t[sub] |= v << bit; };
        put(1, 21, mac), put(1, 25, ilu);
        for (const Src& s : {a, b, c}) {
            if (s.mux == 2) t[1] = (t[1] & ~(15u << 9)) | s.reg << 9;
            if (s.mux == 3) t[1] = (t[1] & ~(255u << 13)) | s.reg << 13;
        }
        put(1, 8, a.neg), put(1, 0, a.swizzle), put(2, 28, a.mux == 1 ? a.reg : 0), put(2, 26, a.mux);
        put(2, 25, b.neg), put(2, 17, b.swizzle), put(2, 13, b.mux == 1 ? b.reg : 0), put(2, 11, b.mux);
        uint32_t cr = c.mux == 1 ? c.reg : 0;
        put(2, 10, c.neg), put(2, 2, c.swizzle), put(2, 0, cr >> 2), put(3, 30, cr & 3), put(3, 28, c.mux);
        if (temp >= 0) put(3, 20, uint32_t(temp)), put(3, mac ? 24 : 16, tmask);
        if (out >= 0) put(3, 12, omask), put(3, 11, 1), put(3, 3, uint32_t(out)), put(3, 2, mac ? 0 : 1);
        p.insert(p.end(), t, t + 4);
    }
    std::shared_ptr<VertexShader> Done(uint32_t fvf) {
        p[p.size() - 1] |= 1;
        auto vs = std::make_shared<VertexShader>();
        FvfInputs(fvf, *vs);
        vs->handle = 1, vs->program = p;
        return vs;
    }
};

static void Grid(Scene& c, uint32_t fvf_handle) {
    // a bumpy, coloured sheet of 24 x 24 squares, indexed
    constexpr int n = 24;
    std::vector<Lv> v;
    std::vector<uint16_t> ix;
    for (int y = 0; y <= n; y++)
        for (int x = 0; x <= n; x++) {
            float fx = float(x) / n * 2 - 1, fy = float(y) / n * 2 - 1;
            v.push_back({fx, fy, 0.3f * std::sin(fx * 5) * std::cos(fy * 4), 0xFF000000u | uint32_t(x * 10) << 16 | uint32_t(y * 10) << 8 | 0x80, fx, fy});
        }
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            uint16_t a = uint16_t(y * (n + 1) + x), b = uint16_t(a + 1), d = uint16_t(a + n + 1), e = uint16_t(d + 1);
            for (uint16_t i : {a, d, b, b, d, e}) ix.push_back(i);
        }
    c.Stream(v.data(), v.size() * sizeof(Lv), sizeof(Lv));
    c.s.vs_handle = fvf_handle;
    c.draw(5, 0, uint32_t(ix.size()), ix.data());
}

static void Perspective(State& s, float turn) {
    auto& w = s.transforms[256];
    float a = std::cos(turn), b = std::sin(turn);
    w = {a, 0, -b, 0, 0, 1, 0, 0, b, 0, a, 0, 0, 0, 2.5f, 1};
    constexpr float n = 0.5f, f = 10;
    s.transforms[3] = {1.5f, 0, 0, 0, 0, 2, 0, 0, 0, 0, f / (f - n), 1, 0, 0, -n * f / (f - n), 0};
}

static bool Near(uint32_t a, uint32_t b, int tolerance = 3) {
    for (int i = 0; i < 32; i += 8)
        if (std::abs(int(a >> i & 255) - int(b >> i & 255)) > tolerance) return false;
    return true;
}

// a scene for the pixels it must leave
static void Expect(const char* name, const std::function<void(Scene&)>& scene, const std::vector<std::array<uint32_t, 3>>& want) {
    static uint32_t depth = Linear(0x50001, 0x2E, kW, kH);
    uint32_t color = Linear(0x50001, 0x12, kW, kH);
    Scene c;
    c.s = Defaults(color, depth);
    c.clear = [&](uint32_t f, uint32_t col, float z, uint32_t st) { g_vk->Clear(c.s, 0, nullptr, f, col, z, st); };
    c.draw = [&](uint32_t p, uint32_t st, uint32_t n, const uint16_t* i) { g_vk->Draw(c.s, p, st, n, reinterpret_cast<const uint8_t*>(i)); };
    c.clear(0xF3, 0xFF000000, 1, 0);
    scene(c);
    Surface out = SurfaceAt(color);
    g_vk->Sync(mem::VirtualFromPhysical(out.data), 0);
    Pixels p = Read(out);
    Save(std::string(name) + "_vk", p);
    g_vk->Present(out);
    for (auto& [x, y, w] : want) {
        if (Near(p.At(x, y), w, g_scale == 1 ? 3 : 40)) continue;
        std::printf("       %s: %u,%u is %08X, not %08X\n", name, x, y, p.At(x, y), w);
        Report(name, false);
        return;
    }
    Report(name, true);
}

// a texture pack: a 64 x 64 DXT1 image, green with a blue level 1, and a file that is no picture
static const std::vector<uint8_t> kPacked = Noise(32 * 32 * 4, 77), kBroken = Noise(32 * 32 * 4, 78);
// one with no alpha on the console and one with, both green and see-through in the pack
static const std::vector<uint8_t> kSolid = Noise(32 * 32 * 4, 79), kSheer = Noise(32 * 32 * 4, 80);
static uint64_t PackKey(uint32_t format, const std::vector<uint8_t>& bytes) {
    uint32_t shape[] = {format, 32, 32};
    return Hash(bytes.data(), bytes.size(), Hash(shape, sizeof(shape)));
}
static void WritePack() {
    std::filesystem::create_directories("textures/replacement/hud");
    auto name = [](uint64_t key) {
        char n[80];
        std::snprintf(n, sizeof(n), "textures/replacement/hud/32x32_%016llx_A8R8G8B8.dds", (unsigned long long)key);
        return std::string(n);
    };
    std::ofstream(name(PackKey(6, kBroken))) << "not a picture";
    uint32_t h[32] = {};
    std::memcpy(h, "DDS ", 4);
    h[1] = 124, h[2] = 0x1007, h[3] = h[4] = 64, h[19] = 32, h[20] = 0x41, h[22] = 32, h[23] = 0xFF0000, h[24] = 0xFF00, h[25] = 0xFF, h[26] = 0xFF000000;
    for (uint64_t key : {PackKey(7, kSolid), PackKey(6, kSheer)}) {
        std::ofstream f(name(key), std::ios::binary);
        f.write(reinterpret_cast<const char*>(h), sizeof(h));
        const uint32_t green = 0x0000FF00;
        for (int i = 0; i < 64 * 64; i++) f.write(reinterpret_cast<const char*>(&green), 4);
    }
    std::fill(h + 21, h + 32, 0);
    h[1] = 124, h[2] = 0x21007, h[3] = h[4] = 64, h[7] = 2, h[19] = 32, h[20] = 4, h[27] = 0x401008;
    std::memcpy(&h[21], "DXT1", 4);
    std::ofstream f(name(PackKey(6, kPacked)), std::ios::binary);
    f.write(reinterpret_cast<const char*>(h), sizeof(h));
    for (int level = 0; level < 2; level++) {
        const uint16_t c = level ? 0x001F : 0x07E0;
        const uint16_t block[4] = {c, c, 0, 0};
        for (int i = 0; i < (level ? 64 : 256); i++) f.write(reinterpret_cast<const char*>(block), sizeof(block));
    }
}

int main(int argc, char** argv) {
    if (argc > 1) g_out = argv[1];
    if (const char* s = std::getenv("XBE_RENDER_SCALE")) g_scale = float(std::atof(s));
    if (!mem::Init()) return 2;
    kernel::g_base = mem::Base();
    WritePack();
    g_vk = CreateBackend();
    if (!g_vk->Init(kW, kH)) return 2;

    // drawn by both renderers

    Compare("gouraud", [](Scene& c) {
        const Tl v[3] = {{160, 10, 0.5f, 1, 0xFFFF0000, 0, 0}, {310, 230, 0.5f, 1, 0xFF00FF00, 0, 0}, {10, 230, 0.5f, 1, 0xFF0000FF, 0, 0}};
        c.Stream(v, sizeof v, sizeof(Tl));
        c.s.vs_handle = kTlFvf;
        c.draw(5, 0, 3, nullptr);
    });
    const uint32_t rgba = Texture(0x06, 32, 32, 1, Noise(32 * 32 * 4, 1));
    Compare("texture point", [&](Scene& c) {
        c.s.textures[0] = rgba;
        Quad(c, 20, 20, 276, 212, 0.5f, 0xFFFFC080, 2, 1.5f);
    });
    // coordinates past 1: when all lie in 0..1 the renderer reads wrap as clamp, as the D3D12 one does
    Compare("texture linear", [&](Scene& c) {
        c.s.textures[0] = rgba;
        c.s.tss[0][kTssMagFilter] = c.s.tss[0][kTssMinFilter] = 2;
        Quad(c, 20, 20, 276, 212, 0.5f, 0xFFFFFFFF, 1.5f, 1.5f);
    });
    Compare("texture perspective", [&](Scene& c) {
        c.s.textures[0] = rgba;
        c.s.tss[0][kTssMagFilter] = c.s.tss[0][kTssMinFilter] = 2;
        Quad(c, 20, 20, 276, 212, 0.5f, 0xFFFFFFFF, 1.5f, 1.5f, 1, 4);
    });
    for (auto [name, format, bytes] : {std::tuple{"dxt1", 0x0Cu, 64u * 64 / 2}, {"dxt3", 0x0Eu, 64u * 64}, {"dxt5", 0x0Fu, 64u * 64},
                                       {"r5g6b5", 0x05u, 64u * 64 * 2}, {"a4r4g4b4", 0x04u, 64u * 64 * 2}, {"a8", 0x19u, 64u * 64}}) {
        uint32_t t = Texture(format, 64, 64, 1, Noise(bytes, format));
        Compare(name, [&](Scene& c) {
            c.s.textures[0] = t;
            c.Simple(kMBlendEnable, 1), c.Simple(kMSrcBlend, 0x302), c.Simple(kMDestBlend, 0x303);
            Quad(c, 32, 32, 288, 224, 0.5f, 0xFFFFFFFF, 1, 0.75f);
        });
    }
    Compare("depth", [](Scene& c) {
        c.s.rs[kRsZEnable] = 1, c.Simple(kMZWriteEnable, 1);
        Quad(c, 40, 40, 200, 180, 0.5f, 0xFFFF0000);
        Quad(c, 100, 80, 280, 220, 0.7f, 0xFF00FF00);
        Quad(c, 10, 100, 150, 230, 0.3f, 0xFF0000FF);
        c.Simple(kMZFunc, 0x202);  // equal
        Quad(c, 10, 100, 150, 230, 0.3f, 0xFFFFFFFF);
    });
    for (auto [name, src, dst, op] : {std::tuple{"blend alpha", 0x302u, 0x303u, 0x8006u}, {"blend add", 1u, 1u, 0x8006u}, {"blend modulate", 0x306u, 0u, 0x8006u},
                                      {"blend subtract", 1u, 1u, 0x800Bu}, {"blend constant", 0x8001u, 0x8002u, 0x8006u}, {"blend max", 1u, 1u, 0x8008u}})
        Compare(name, [&, src = src, dst = dst, op = op](Scene& c) {
            c.Simple(kMBlendEnable, 1), c.Simple(kMSrcBlend, src), c.Simple(kMDestBlend, dst), c.Simple(kMBlendOp, op), c.Simple(kMBlendColor, 0xFF4080C0);
            Quad(c, 40, 40, 200, 180, 0.5f, 0x80FF8020);
            Quad(c, 100, 80, 280, 220, 0.5f, 0x4020F0A0);
        });
    Compare("alpha test", [&](Scene& c) {
        c.s.textures[0] = rgba;
        c.Simple(kMAlphaTestEnable, 1), c.Simple(kMAlphaFunc, 0x206), c.Simple(kMAlphaRef, 100);
        Quad(c, 20, 20, 276, 212, 0.5f, 0xFFFFFFFF);
    });
    Compare("write mask", [](Scene& c) {
        c.Simple(kMColorWriteEnable, 0x00010000);
        Quad(c, 40, 40, 200, 180, 0.5f, 0xFFFFFFFF);
        c.Simple(kMColorWriteEnable, 0x00000001);
        Quad(c, 100, 80, 280, 220, 0.5f, 0xFFFFFFFF);
    });
    Compare("stencil", [](Scene& c) {
        c.s.rs[kRsStencilEnable] = 1;
        c.Simple(kMStencilRef, 5), c.Simple(kMStencilPass, 0x1E01), c.Simple(kMColorWriteEnable, 0);
        Quad(c, 80, 60, 240, 180, 0.5f, 0xFFFFFFFF);
        c.Simple(kMColorWriteEnable, 0x01010101), c.Simple(kMStencilFunc, 0x202), c.Simple(kMStencilPass, 0x8507);
        Quad(c, 0, 0, 200, 240, 0.5f, 0xFFFF0000);
        c.Simple(kMStencilRef, 6);
        Quad(c, 0, 0, 320, 120, 0.5f, 0xFF00FF00);
    });
    Compare("scissor viewport", [](Scene& c) {
        c.s.viewport = {40, 30, 200, 150, 0, 1};
        c.s.scissor_count = 1, c.s.scissors[0] = 60, c.s.scissors[1] = 20, c.s.scissors[2] = 180, c.s.scissors[3] = 140;
        c.clear(0xF0, 0xFF808000, 1, 0);
        Quad(c, 0, 0, 320, 240, 0.5f, 0xFFFFFFFF);
    });
    for (auto [name, cull] : {std::pair{"transform", 0u}, {"cull cw", 0x900u}, {"cull ccw", 0x901u}})
        Compare(name, [&, cull = cull](Scene& c) {
            c.s.rs[kRsZEnable] = 1, c.Simple(kMZWriteEnable, 1), c.s.rs[kRsCullMode] = cull;
            c.s.textures[0] = rgba;
            c.s.tss[0][kTssMagFilter] = c.s.tss[0][kTssMinFilter] = 2;
            Perspective(c.s, cull == 0x900 ? 3.6f : 0.6f);
            Grid(c, kLvFvf);
        }, 12);
    Compare("vertex program", [&](Scene& c) {
        c.s.rs[kRsZEnable] = 1, c.Simple(kMZWriteEnable, 1);
        Perspective(c.s, 0.6f);
        // world, projection and viewport in c0 to c3 as rows for dp4, the way the XDK's shaders finish a position
        float wp[16], vp[16] = {kW / 2.f, 0, 0, 0, 0, -(kH / 2.f), 0, 0, 0, 0, c.s.zscale, 0, kW / 2.f, kH / 2.f, 0, 1};
        auto mul = [](const float* x, const float* y, float* o) {
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < 4; j++) o[i * 4 + j] = x[i * 4] * y[j] + x[i * 4 + 1] * y[4 + j] + x[i * 4 + 2] * y[8 + j] + x[i * 4 + 3] * y[12 + j];
        };
        mul(c.s.transforms[256].data(), c.s.transforms[3].data(), wp);
        (void)vp;
        for (int r = 0; r < 4; r++)
            for (int i = 0; i < 4; i++) c.s.vsc[size_t(r)][size_t(i)] = wp[i * 4 + r];
        c.s.vsc[4] = {kW / 2.f, -(kH / 2.f), c.s.zscale, 0}, c.s.vsc[5] = {kW / 2.f, kH / 2.f, 0, 0}, c.s.vsc[6] = {0.5f, 0.25f, 0.8f, 1};
        Asm a;
        using A = Asm;
        const A::Src x{1, 0}, v0 = A::In(0);
        for (uint32_t r = 0; r < 4; r++) a.Op(7, 0, v0, A::C(r), x, -1, 0, 0, 8u >> r);  // dp4 r0.xyzw
        a.Op(1, 0, A::R(0), x, x, 0, 1);                                                  // mov oPos.w, r0
        a.Op(0, 3, x, x, A::R(0, 0xFF), -1, 0, 1, 15);                                    // rcc r1, r0.w
        a.Op(2, 0, A::R(0), A::R(1), x, -1, 0, 2, 14);                                    // mul r2.xyz, r0, r1
        a.Op(4, 0, A::R(2), A::C(4), A::C(5), 0, 14);                                     // two constants: refused by the hardware, so split below
        a.p.resize(a.p.size() - 4);
        a.Op(2, 0, A::R(2), A::C(4), x, -1, 0, 3, 14);                                    // mul r3.xyz, r2, c4
        a.Op(3, 0, A::R(3), x, A::C(5), 0, 14);                                           // add oPos.xyz, r3, c5
        a.Op(2, 0, A::In(3, 0x93), A::C(6), x, 3, 15);                                    // mul oD0, v3.zxyw-ish, c6
        a.Op(1, 0, A::In(9), x, x, 9, 15);                                                // mov oT0, v9
        c.s.vs = a.Done(kLvFvf);
        Grid(c, 1);
        c.s.vs = nullptr;
    }, 12);
    Compare("combiners", [&](Scene& c) {
        auto ps = std::make_shared<PixelShader>();
        ps->handle = 1;
        uint32_t* d = ps->def;
        d[53] = 2;                // two stages
        d[34] = 0x08040120 | 0;   // rgb: t0 * v0, c0 * 1
        d[45] = 0x00000C00;       // sum to r0
        d[0] = 0x18142010, d[26] = 0x00000C00;
        d[35] = 0x0C022D20, d[46] = 0x00000C00;
        d[1] = 0x1C302030, d[27] = 0x00000C00;
        d[8] = 0x0000000C, d[9] = 0x00001C80;
        c.s.ps = ps;
        c.s.rs[kRsPsTextureModes] = 1;
        c.s.textures[0] = rgba;
        c.Simple(kMPsConstant0, 0xFF203010), c.Simple(kMPsConstant1, 0xFFC0FFA0);
        Quad(c, 20, 20, 276, 212, 0.5f, 0xFFFFC080);
    });
    Compare("render to texture", [](Scene& c) {
        Surface screen = c.s.rt;
        uint32_t t = Linear(0x40001, 0x12, kW, kH), other = Linear(0x50001, 0x12, kW, kH, mem::VirtualFromPhysical(R32(t + 4)));
        c.s.rt = SurfaceAt(other);
        c.clear(0xF0, 0xFF400000, 1, 0);
        Quad(c, 60, 40, 260, 200, 0.5f, 0xFF00C0FF);
        c.s.rt = screen;
        c.s.textures[0] = t;
        Quad(c, 32, 24, 160, 120, 0.5f, 0xFFFFFFFF, kW, kH);
        Quad(c, 170, 100, 310, 230, 0.5f, 0xFF80FF80, kW, kH);
    });
    Compare("copy", [](Scene& c) {
        Quad(c, 60, 40, 260, 200, 0.5f, 0xFF00C0FF);
        Surface screen = c.s.rt, other = SurfaceAt(Linear(0x50001, 0x12, kW, kH));
        c.copy(screen, other);
        c.clear(0xF0, 0xFFFFFFFF, 1, 0);
        c.copy(other, screen);
    });

    // for the pixels alone

    Expect("point", [](Scene& c) {
        std::vector<Tl> v;
        for (int i = 0; i < 100; i++) v.push_back({20.5f + float(i), 50.5f, 0.5f, 1, 0xFFFF8000, 0, 0});
        c.Stream(v.data(), v.size() * sizeof(Tl), sizeof(Tl));
        c.s.vs_handle = kTlFvf;
        c.draw(1, 0, 100, nullptr);
    }, {{30, 50, 0xFFFF8000}, {100, 50, 0xFFFF8000}, {30, 60, 0xFF000000}, {10, 50, 0xFF000000}});
    Expect("line", [](Scene& c) {
        const Tl v[2] = {{20, 50.5f, 0.5f, 1, 0xFF00FF00, 0, 0}, {200, 50.5f, 0.5f, 1, 0xFF00FF00, 0, 0}};
        c.Stream(v, sizeof v, sizeof(Tl));
        c.s.vs_handle = kTlFvf;
        c.draw(2, 0, 2, nullptr);
    }, {{30, 50, 0xFF00FF00}, {190, 50, 0xFF00FF00}, {100, 53, 0xFF000000}});
    Expect("lit", [](Scene& c) {
        struct Nv { float x, y, z, nx, ny, nz; };
        const Nv v[4] = {{-1, 1, 0.5f, 0, 0, -1}, {1, 1, 0.5f, 0, 0, -1}, {1, -1, 0.5f, 0, 0, -1}, {-1, -1, 0.5f, 0, 0, -1}};
        c.Stream(v, sizeof v, sizeof(Nv));
        c.s.vs_handle = 0x12;
        c.s.rs[kRsLighting] = 1, c.s.rs[kRsAmbient] = 0xFF200000;
        c.s.material = {1, 0.5f, 0.25f, 1, 1, 1, 1, 1};
        c.s.light_enable = 1;
        auto& l = c.s.lights[0];
        l[0] = 3, l[1] = l[2] = l[3] = l[4] = F(1);         // directional, white
        l[18] = F(1);                                        // along z, into the screen
        c.draw(8, 0, 4, nullptr);
    }, {{160, 120, 0xFFFF8040}, {20, 20, 0xFFFF8040}});
    {
        // six faces of one colour each
        std::vector<uint8_t> faces;
        static const uint32_t colours[6] = {0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFF00, 0xFFFF00FF, 0xFF00FFFF};
        for (uint32_t f : colours)
            for (int i = 0; i < 1024; i++) faces.insert(faces.end(), reinterpret_cast<uint8_t*>(&f), reinterpret_cast<uint8_t*>(&f) + 4);
        uint32_t t = Texture(0x06, 32, 32, 1, faces, true);
        auto face = [&](float x, float y, float z, uint32_t want) {
            Expect("cube", [&](Scene& c) {
                struct Cv { float x, y, z, w, u, v, r; };
                Cv v[4] = {{0, 0, 0.5f, 1, x, y, z}, {320, 0, 0.5f, 1, x, y, z}, {320, 240, 0.5f, 1, x, y, z}, {0, 240, 0.5f, 1, x, y, z}};
                c.Stream(v, sizeof v, sizeof(Cv));
                c.s.vs_handle = 0x4 | 0x100 | 1 << 16;
                c.s.textures[0] = t;
                c.draw(8, 0, 4, nullptr);
            }, {{160, 120, want}});
        };
        face(1, 0, 0, colours[0]), face(-1, 0, 0, colours[1]), face(0, 1, 0, colours[2]), face(0, -1, 0, colours[3]), face(0, 0, 1, colours[4]), face(0, 0, -1, colours[5]);
    }
    {
        // a shadow map: a nearer square in a depth texture, tested at a depth between
        uint32_t t = Linear(0x40001, 0x2E, kW, kH), zs = Linear(0x50001, 0x2E, kW, kH, mem::VirtualFromPhysical(R32(t + 4)));
        Expect("shadow", [&](Scene& c) {
            Surface depth = c.s.zs;
            c.s.zs = SurfaceAt(zs);
            c.clear(3, 0, 1, 0);
            c.s.rs[kRsZEnable] = 1, c.Simple(kMZWriteEnable, 1), c.Simple(kMColorWriteEnable, 0);
            Quad(c, 100, 60, 220, 180, 0.25f, 0xFFFFFFFF);
            c.s.zs = depth, c.s.rs[kRsZEnable] = 0, c.Simple(kMColorWriteEnable, 0x01010101);
            struct Sv { float x, y, z, w, u, v, r; };
            constexpr float z = 0.5f * 16777215;
            Sv v[4] = {{0, 0, 0.5f, 1, 0, 0, z}, {320, 0, 0.5f, 1, kW, 0, z}, {320, 240, 0.5f, 1, kW, kH, z}, {0, 240, 0.5f, 1, 0, kH, z}};
            c.Stream(v, sizeof v, sizeof(Sv));
            c.s.vs_handle = 0x4 | 0x100 | 1 << 16;
            c.s.textures[0] = t;
            c.s.rs[kRsShadowFunc] = 0x204;  // lit where the stored depth is greater
            c.draw(8, 0, 4, nullptr);
        }, {{160, 120, 0}, {20, 20, 0xFFFFFFFF}, {300, 200, 0xFFFFFFFF}});
    }
    Expect("feedback", [](Scene& c) {
        Quad(c, 0, 0, 160, 240, 0.5f, 0xFF4080FF);
        c.s.textures[0] = Linear(0x40001, 0x12, kW, kH, mem::VirtualFromPhysical(c.s.rt.data));
        c.Simple(kMBlendEnable, 1), c.Simple(kMSrcBlend, 1), c.Simple(kMDestBlend, 1);
        Quad(c, 0, 0, 320, 240, 0.5f, 0xFFFFFFFF, kW, kH);
    }, {{80, 120, 0xFF80FFFF}, {240, 120, 0xFF000000}});
    Expect("clear channels", [](Scene& c) {
        c.clear(0x10, 0xFFFFFFFF, 1, 0);  // red alone
    }, {{160, 120, 0xFFFF0000}});
    Expect("fog", [](Scene& c) {
        // linear from 0 to 1, a square at half of it
        const Lv v[4] = {{-1, 1, 0.5f, 0xFFFF0000, 0, 0}, {1, 1, 0.5f, 0xFFFF0000, 0, 0}, {1, -1, 0.5f, 0xFFFF0000, 0, 0}, {-1, -1, 0.5f, 0xFFFF0000, 0, 0}};
        c.Stream(v, sizeof v, sizeof(Lv));
        c.s.vs_handle = kLvFvf;
        c.s.rs[kRsFogEnable] = 1, c.s.rs[kRsFogTableMode] = 3, c.s.rs[kRsFogColor] = 0x000000FF;
        c.s.rs[kRsFogStart] = F(0), c.s.rs[kRsFogEnd] = F(1);
        c.draw(8, 0, 4, nullptr);
    }, {{160, 120, 0xFF800080}});
    app::Get().view_distance = 1.5f;
    for (uint32_t end : {1u, 0u}) {  // the same halfway, thinner; and at its end, whole
        Expect(end ? "thinner fog" : "fog at its end", [end](Scene& c) {
            const Lv v[4] = {{-1, 1, 0.5f, 0xFFFF0000, 0, 0}, {1, 1, 0.5f, 0xFFFF0000, 0, 0}, {1, -1, 0.5f, 0xFFFF0000, 0, 0}, {-1, -1, 0.5f, 0xFFFF0000, 0, 0}};
            c.Stream(v, sizeof v, sizeof(Lv));
            c.s.vs_handle = kLvFvf;
            c.s.rs[kRsFogEnable] = 1, c.s.rs[kRsFogTableMode] = 3, c.s.rs[kRsFogColor] = 0x000000FF;
            c.s.rs[kRsFogStart] = F(0), c.s.rs[kRsFogEnd] = F(end ? 1 : 0.5f);
            c.draw(8, 0, 4, nullptr);
        }, {{160, 120, end ? 0xFFAE0051 : 0xFF0000FF}});
    }
    Expect("no fog with a far view", [](Scene& c) { Quad(c, 0, 0, 320, 240, 0.5f, 0xFF00FF00); }, {{160, 120, 0xFF00FF00}});
    app::Get().view_distance = 1;
    Expect("cpu pixels", [](Scene& c) {
        // the title locks the target after the GPU drew it and writes a block
        Quad(c, 0, 0, 320, 240, 0.5f, 0xFF00FF00);
        uint32_t va = mem::VirtualFromPhysical(c.s.rt.data);
        g_vk->Sync(va, 0);
        MarkDirty(c.s.rt.header);
        for (uint32_t y = 100; y < 120; y++)
            for (uint32_t x = 100; x < 120; x++) W32(va + y * kW * 4 + x * 4, 0xFF123456);
        Quad(c, 200, 0, 320, 240, 0.5f, 0xFF0000FF);
    }, {{110, 110, 0xFF123456}, {50, 50, 0xFF00FF00}, {250, 110, 0xFF0000FF}});
    Expect("palette change", [](Scene& c) {
        // two colours of one palette within a frame
        uint32_t t = Texture(0x0B, 8, 8, 1, std::vector<uint8_t>(64, 3)), colours = Alloc(1024);
        c.s.textures[0] = t, c.s.palettes[0] = Header(0x30001, colours, 0, 0);
        W32(colours + 12, 0xFFFF0000);
        Quad(c, 0, 0, 160, 240, 0.5f, 0xFFFFFFFF);
        W32(colours + 12, 0xFF0000FF);
        Quad(c, 160, 0, 320, 240, 0.5f, 0xFFFFFFFF);
    }, {{80, 120, 0xFFFF0000}, {240, 120, 0xFF0000FF}});
    {
        // a visibility test: 100 x 50 pixels in front, as many behind
        uint32_t report = mem::AllocSystem(16);
        W32(report + 12, 0x01000000);
        Expect("visibility", [&](Scene& c) {
            c.s.rs[kRsZEnable] = 1, c.Simple(kMZWriteEnable, 1);
            Quad(c, 160, 0, 320, 240, 0.2f, 0xFFFFFFFF);
            g_vk->ClearReport();
            c.Simple(kMCountEnable, 1);
            Quad(c, 20, 20, 120, 70, 0.5f, 0xFFFF0000);
            Quad(c, 200, 20, 300, 70, 0.5f, 0xFFFF0000);
            c.Simple(kMCountEnable, 0);
            g_vk->GetReport(report);
        }, {{50, 50, 0xFFFF0000}, {250, 50, 0xFFFFFFFF}});
        double pixels = R32(report + 8);
        Report("visibility count", !R32(report + 12) && std::fabs(pixels - 5000) <= 60, "%.0f of 5000 pixels", pixels);
    }
    {
        // a read that does not wait gets the picture some frames later
        uint32_t color = Linear(0x50001, 0x12, kW, kH), va = mem::VirtualFromPhysical(R32(color + 4)), depth = Linear(0x50001, 0x2E, kW, kH);
        State s = Defaults(color, depth);
        for (int i = 0; i < 6; i++) {
            g_vk->Clear(s, 0, nullptr, 0xF0, 0xFF112233, 1, 0);
            g_vk->SyncLate(va);
            g_vk->Present(SurfaceAt(color));
            g_vk->WaitGpuFrame(uint64_t(i));
        }
        Report("late read", Near(R32(va + 5000), 0xFF112233, 0));
        // the screen: the picture 16:9 in 1280 x 720, through a gamma ramp that turns it over
        uint8_t ramp[768];
        for (int i = 0; i < 768; i++) ramp[i] = uint8_t(255 - i % 256);
        g_vk->SetGamma(ramp);
        g_vk->Present(SurfaceAt(color));
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0, at = 0;
        bool ok = vulkan::ReadScreen(px, w, h);
        if (ok) std::memcpy(&at, &px[(size_t(h / 2) * w + w / 2) * 4], 4);
        Report("screen", ok && w == 1280 && Near(at, 0xFFEEDDCC, 1));
    }
    {
        // the pack's image comes in once it has loaded; the console's stays for a file that does not load
        uint32_t color = Linear(0x50001, 0x12, kW, kH), va = mem::VirtualFromPhysical(R32(color + 4)), depth = Linear(0x50001, 0x2E, kW, kH);
        const uint32_t packed = Texture(6, 32, 32, 1, kPacked), broken = Texture(6, 32, 32, 1, kBroken);
        const uint32_t pitch = (kW * 4 + 63) & ~63u;
        uint32_t near = 0, far = 0, kept = 0;
        for (int i = 0; i < 100 && near != 0xFF00FF00; i++) {
            Scene c;
            c.s = Defaults(color, depth);
            c.draw = [&](uint32_t prim, uint32_t start, uint32_t count, const uint16_t* indices) { g_vk->Draw(c.s, prim, start, count, reinterpret_cast<const uint8_t*>(indices)); };
            g_vk->Clear(c.s, 0, nullptr, 0xF0, 0xFF000000, 1, 0);
            c.s.textures[0] = packed;
            Quad(c, 0, 0, 64, 64, 0.5f, 0xFFFFFFFF);
            c.s.tss[0][kTssMipFilter] = 1;
            Quad(c, 100, 0, 104, 4, 0.5f, 0xFFFFFFFF);
            c.s.textures[0] = broken;
            Quad(c, 200, 0, 232, 32, 0.5f, 0xFFFFFFFF);
            g_vk->Sync(va, 0);
            near = R32(va + 32 * pitch + 32 * 4), far = R32(va + 2 * pitch + 102 * 4), kept = R32(va + 200 * 4);
            g_vk->Present(SurfaceAt(color));
            usleep(10000);
        }
        uint32_t first;
        std::memcpy(&first, kBroken.data(), 4);
        Report("texture pack", near == 0xFF00FF00 && far == 0xFF0000FF);
        Report("texture pack, bad file", Near(kept & 0xFFFFFF, first & 0xFFFFFF, 1));
    }
    {
        // a wall that is solid on the console stays solid, whatever the pack's picture has in its alpha
        uint32_t color = Linear(0x50001, 0x12, kW, kH), va = mem::VirtualFromPhysical(R32(color + 4)), depth = Linear(0x50001, 0x2E, kW, kH);
        const uint32_t solid = Texture(7, 32, 32, 1, kSolid), sheer = Texture(6, 32, 32, 1, kSheer), pitch = (kW * 4 + 63) & ~63u;
        uint32_t wall = 0, glass = 0;
        for (int i = 0; i < 100 && !(wall == 0xFF00FF00 && glass == 0xFFFF0000); i++) {
            Scene c;
            c.s = Defaults(color, depth);
            c.draw = [&](uint32_t prim, uint32_t start, uint32_t count, const uint16_t* indices) { g_vk->Draw(c.s, prim, start, count, reinterpret_cast<const uint8_t*>(indices)); };
            g_vk->Clear(c.s, 0, nullptr, 0xF0, 0xFFFF0000, 1, 0);
            c.Simple(kMAlphaTestEnable, 1), c.Simple(kMAlphaFunc, 0x204), c.Simple(kMAlphaRef, 128);  // greater
            c.s.textures[0] = solid;
            Quad(c, 0, 0, 64, 64, 0.5f, 0xFFFFFFFF);
            c.s.textures[0] = sheer;
            Quad(c, 100, 0, 164, 64, 0.5f, 0xFFFFFFFF);
            g_vk->Sync(va, 0);
            wall = R32(va + 32 * pitch + 32 * 4), glass = R32(va + 32 * pitch + 132 * 4);
            g_vk->Present(SurfaceAt(color));
            usleep(10000);
        }
        Report("texture pack, solid walls", wall == 0xFF00FF00 && glass == 0xFFFF0000);
        auto opaque = [](uint32_t format, std::vector<uint8_t> block) {
            TextureDesc d;
            d.format = format, d.width = d.height = 4, d.levels = d.depth = 1;
            return Opaque(d, block.data(), nullptr);
        };
        Report("solid textures", opaque(0x0C, {0, 0, 1, 0, 0, 0, 0, 0}) && !opaque(0x0C, {0, 0, 1, 0, 0, 0, 0, 3}) && opaque(0x0C, {1, 0, 0, 0, 0, 0, 0, 3}) &&
               opaque(0x0F, {255, 255, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}) == false && opaque(0x0F, {255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}) &&
               !opaque(0x0F, {254, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}) && !opaque(0x0E, {255, 255, 255, 255, 255, 255, 255, 0x7F, 0, 0, 0, 0, 0, 0, 0, 0}));
    }
    // blood over a skinned mesh in perspective: bone 0 is hurt in front, bone 1 half as much behind, bone 2 not at all
    for (bool seen : {true, false}) {
        const std::vector<uint8_t> red = [] {
            std::vector<uint8_t> v(8 * 8 * 4);
            for (size_t i = 0; i < v.size(); i += 4) v[i + 2] = 0xC0, v[i + 3] = 0xFF;
            return v;
        }();
        Expect(seen ? "wounds" : "wounds, bones not seen", [&](Scene& c) {
            struct Sv {
                float p[3], bone, n[3], u, v;
            };
            std::vector<Sv> v;
            // six strips: each bone facing the front (z < 0), then away; tilted, so depths differ all over
            for (int i = 0; i < 6; i++) {
                const float x0 = -1 + i / 3.0f, x1 = x0 + 1 / 3.0f, n = i % 2 ? 0.7f : -0.7f;
                for (auto [x, y] : {std::pair{x0, 1.0f}, {x1, 1.0f}, {x1, -1.0f}, {x0, -1.0f}})
                    v.push_back({{x, y, x * 0.37f + y * 0.21f}, float(i / 2), {0, 0.7f, n}, x * 3, y * 3});
            }
            c.Stream(v.data(), v.size() * sizeof(Sv), sizeof(Sv));
            Asm a;
            using A = Asm;
            const A::Src no{1, 0};
            auto bone = [&] { a.p[a.p.size() - 1] |= 2; };  // the constant is read through a0
            a.Op(2, 0, A::In(2, 0), A::C(7), no, -1, 0, 5, 8);                               // mul r5.x, v2.x, c7
            a.Op(13, 0, A::R(5, 0), no, no, -1, 0);                                          // mov a0.x, r5.x
            for (uint32_t r = 0; r < 3; r++) a.Op(7, 0, A::In(0), A::C(100 + r), no, -1, 0, 6, 8u >> r), bone();
            for (uint32_t r = 0; r < 3; r++) a.Op(5, 0, A::In(3), A::C(100 + r), no, -1, 0, 7, 8u >> r), bone();
            a.Op(1, 0, A::C(8, 0xFF), no, no, -1, 0, 6, 1);                                  // mov r6.w, 1
            for (uint32_t r = 0; r < 4; r++) a.Op(7, 0, A::R(6), A::C(r), no, -1, 0, 0, 8u >> r);
            a.Op(1, 0, A::R(0), no, no, 0, 1);
            a.Op(0, 3, no, no, A::R(0, 0xFF), -1, 0, 1, 15);
            a.Op(2, 0, A::R(0), A::R(1), no, -1, 0, 2, 14);
            a.Op(2, 0, A::R(2), A::C(4), no, -1, 0, 3, 14);
            a.Op(3, 0, A::R(3), no, A::C(5), 0, 14);
            a.Op(1, 0, A::C(8), no, no, 3, 15);                                              // mov oD0, c8
            a.Op(1, 0, A::In(9), no, no, 9, 15);
            auto vs = a.Done(kLvFvf);
            vs->inputs = {};
            vs->inputs[0] = {0, 0, 0x32}, vs->inputs[2] = {0, 12, 0x12}, vs->inputs[3] = {0, 16, 0x32}, vs->inputs[9] = {0, 28, 0x22};
            c.s.vs = vs, c.s.vs_handle = 1;
            Perspective(c.s, 0.3f);
            float wp[16];
            const auto &x = c.s.transforms[256], &y = c.s.transforms[3];
            for (size_t i = 0; i < 4; i++)
                for (size_t j = 0; j < 4; j++) wp[i * 4 + j] = x[i * 4] * y[j] + x[i * 4 + 1] * y[4 + j] + x[i * 4 + 2] * y[8 + j] + x[i * 4 + 3] * y[12 + j];
            for (size_t r = 0; r < 4; r++)
                for (size_t i = 0; i < 4; i++) c.s.vsc[r][i] = wp[i * 4 + r];
            c.s.vsc[4] = {kW / 2.f, -(kH / 2.f), c.s.zscale, 0}, c.s.vsc[5] = {kW / 2.f, kH / 2.f, 0, 0};
            c.s.vsc[7] = {3, 3, 3, 3}, c.s.vsc[8] = {1, 1, 1, 1};
            for (size_t i = 0; i < 9; i++) c.s.vsc[100 + i][i % 3] = 1;
            c.s.rs[kRsZEnable] = 1, c.Simple(kMZWriteEnable, 1);
            c.s.tss[0][kTssColorOp] = c.s.tss[0][kTssAlphaOp] = 1;
            c.draw(8, 0, 24, nullptr);
            std::array<int16_t, 192> bone_of;
            for (int i = 0; i < 192; i++) bone_of[size_t(i)] = int16_t(seen && i >= 100 && i < 109 ? (i - 100) / 3 : -1);
            const Wounds w{Texture(6, 8, 8, 1, red), 1, {{1, 0}, {0, 0.5f}, {0, 0}}};
            State before = c.s;
            {
                WoundPass pass(c.s, w, bone_of);
                if (!pass.Drawn()) Report("wounds are drawn", false);
                c.draw(8, 0, 24, nullptr);
            }
            Report("wounds leave the state", before.simple == c.s.simple && before.rs == c.s.rs && before.tss == c.s.tss &&
                                                 before.textures == c.s.textures && before.vs == c.s.vs && before.ps == c.s.ps);
            c.Simple(kMZWriteEnable, 0);
            Report("no wounds without depth", !WoundPass(c.s, w, bone_of).Drawn());
            c.Simple(kMZWriteEnable, 1);
            Report("no wounds when unhurt", !WoundPass(c.s, {w.texture, 1, {{0, 0}, {0, 0}, {0, 0}}}, bone_of).Drawn());
        }, {{84, 120, 0xFFC00000}, {112, 120, 0xFFFFFFFF}, {142, 120, 0xFFFFFFFF}, {174, 120, 0xFFE07F7F}, {204, 120, 0xFFFFFFFF},
            {240, 120, 0xFFFFFFFF}, {84, 90, 0xFFC00000}, {86, 140, 0xFFC00000}, {176, 150, 0xFFE07F7F}});
    }
    Report("validation", vulkan::ValidationErrors() == 0, "%.0f errors", vulkan::ValidationErrors());
    std::printf(g_failed ? "%d checks failed\n" : "Vulkan renderer tests passed\n", g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed != 0);
}
