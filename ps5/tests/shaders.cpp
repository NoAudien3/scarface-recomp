// random shader programs, combiners and fixed function states through the translator and glslang: shaders <count> <out folder>
// writes one SPIR-V file per shader for spirv-val; the exit code counts the ones that did not compile
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>

#include "../spirv.h"
#include "gpu/shaders.h"

using namespace gpu;

static std::mt19937 rng(1);
static uint32_t Rnd(uint32_t n) { return rng() % n; }
static int failed = 0, written = 0;
static const char* dir;

static void Try(const std::string& hlsl, spirv::Stage stage) {
    auto code = spirv::Compile(hlsl, "main", stage);
    if (code.empty()) {
        failed++;
        std::ofstream(std::string(dir) + "/failed.hlsl") << hlsl;
        return;
    }
    std::ofstream f(std::string(dir) + "/" + std::to_string(written++) + ".spv", std::ios::binary);
    f.write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size() * 4));
}

static void Put(uint32_t* t, int sub, int bit, int len, uint32_t v) { t[sub] = (t[sub] & ~(((1u << len) - 1) << bit)) | v << bit; }

// four combiner inputs; register 15, E times F, is the final combiner's alone
static uint32_t Inputs() {
    uint32_t v = rng();
    for (int i = 0; i < 32; i += 8)
        if (((v >> i) & 0xF) == 0xF) v ^= 1u << i;
    return v;
}

static std::vector<uint32_t> Program() {
    std::vector<uint32_t> p(4 * (1 + Rnd(24)));
    for (size_t n = 0; n < p.size(); n += 4) {
        uint32_t* t = &p[n];
        for (int i = 0; i < 4; i++) t[i] = rng();
        Put(t, 1, 21, 4, Rnd(14)), Put(t, 1, 25, 3, Rnd(8)), Put(t, 1, 13, 8, Rnd(192));
        // operand muxes 1 to 3 and temporaries up to R12: a at 2:26 and 2:28, b 2:11 and 2:13, c 3:28 and 2:0 with 3:30
        Put(t, 2, 26, 2, 1 + Rnd(3)), Put(t, 2, 11, 2, 1 + Rnd(3)), Put(t, 3, 28, 2, 1 + Rnd(3));
        Put(t, 2, 28, 4, Rnd(13)), Put(t, 2, 13, 4, Rnd(13)), Put(t, 2, 0, 2, Rnd(3)), Put(t, 3, 30, 2, Rnd(4));
        Put(t, 3, 20, 4, Rnd(13)), Put(t, 3, 0, 1, n + 4 == p.size());
    }
    return p;
}

int main(int argc, char** argv) {
    int count = argc > 1 ? std::atoi(argv[1]) : 100;
    dir = argc > 2 ? argv[2] : ".";
    g_reversed_depth = true;
    Try(PointHlsl(), spirv::Stage::Geometry);
    for (int n = 0; n < count; n++) {
        uint16_t regs = uint16_t(rng());
        uint64_t decode = 0;
        for (int r = 0; r < 16; r++) decode |= uint64_t(Rnd(6)) << (r * 4);
        if (Rnd(2)) decode = 0;
        std::string vs;
        if (Rnd(2)) {
            VertexShader wounded;
            wounded.program = Program();
            for (auto& in : wounded.inputs) in = {int(Rnd(2)) - 1, 0, Rnd(2) ? 0x16u : 0x40u};
            vs = VertexProgramHlsl(wounded.program, regs, decode, Rnd(4) ? nullptr : &wounded);
        } else {
            FixedKey f;
            f.light = rng() & 0xFF0F, f.types = rng();
            static const uint32_t counts[] = {0, 2, 3, 4};
            for (uint32_t& t : f.tex) t = Rnd(4) | Rnd(4) << 4 | counts[Rnd(4)] << 8 | Rnd(2) << 11 | (1 + Rnd(4)) << 12;
            vs = FixedVertexHlsl(regs, Rnd(3) == 0, decode, f);
        }
        vs = ReversedDepthHlsl(vs);
        Try(Rnd(4) ? vs : QuadHlsl(vs), spirv::Stage::Vertex);

        PixelKey k;
        std::memset(&k, 0, sizeof k);
        k.alphakill = Rnd(16), k.two_sided = Rnd(2), k.alphatest = Rnd(2), k.proj = Rnd(16), k.quad = Rnd(4) == 0;
        for (TexInfo& t : k.tex) {
            t.kind = uint8_t(Rnd(4)), t.rect = uint8_t(Rnd(2));
            if (t.kind == kTex2D && Rnd(3) == 0) t.shadow = uint8_t(1 + Rnd(2));
            else if (t.kind == kTex2D) t.flags = uint8_t(Rnd(4) << 2);
        }
        if (Rnd(2)) {
            k.programmable = 1, k.count = 1 + Rnd(8) | Rnd(2) << 8 | Rnd(2) << 12 | Rnd(2) << 16;
            for (int i = 0; i < 8; i++) k.rgb_in[i] = Inputs(), k.rgb_out[i] = rng() & 0xFFFFF, k.a_in[i] = Inputs(), k.a_out[i] = rng() & 0xFFF;
            if (Rnd(2)) k.final_abcd = rng(), k.final_efg = Inputs();
            k.dot_mapping = Rnd(4) | Rnd(4) << 4 | Rnd(4) << 8, k.compare_mode = rng(), k.input_texture = Rnd(2) << 16 | Rnd(3) << 20;
            // the modes each stage allows
            static const uint32_t modes[4][8] = {{0, 1, 2, 3, 4, 5, 1, 1}, {1, 4, 5, 6, 7, 0xF, 0x10, 0x11}, {1, 9, 6, 0xF, 0x10, 0x11, 4, 0}, {1, 9, 0xD, 0xE, 0xC, 6, 0xF, 0}};
            for (int i = 0; i < 4; i++) {
                uint32_t m = modes[i][Rnd(8)];
                if (k.tex[i].shadow && m != 2) m = 1;
                k.tex_modes |= m << (i * 5);
            }
            // a dot product chain needs the products before it
            uint32_t m3 = k.tex_modes >> 15;
            if (m3 == 0xD || m3 == 0xE || m3 == 0xC) k.tex_modes = (k.tex_modes & ~0x7FE0u) | 0x11 << 5 | 0x11 << 10;
            else if (m3 == 9) k.tex_modes = (k.tex_modes & ~0x7C00u) | 0x11 << 10;
            if (((k.tex_modes >> 10) & 0x1F) == 9) k.tex_modes = (k.tex_modes & ~0x3E0u) | 0x11 << 5;
        } else {
            for (auto& f : k.ff) {
                f[0] = Rnd(27), f[4] = Rnd(27), f[8] = Rnd(2) ? 1 : 5;
                for (int a : {1, 2, 3, 5, 6, 7}) f[a] = Rnd(6) | Rnd(4) << 4;
            }
        }
        Try(PixelHlsl(k), spirv::Stage::Pixel);
    }
    std::printf("%d shaders compiled, %d failed\n", written, failed);
    return failed != 0;
}
