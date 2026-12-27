// A title that checks a console before the game is built: guest memory, threads and fibers with the made up image, the
// Vulkan driver, sound and the controller. It contains nothing of the game. Built with build.sh -t check.
//   screen: green when memory and fibers work, red when not; a turning triangle; a square the left stick moves
//   cross: a tone and white square   options: closes the title   log: /data/scarface/check, or the title's folder
#include <xmmintrin.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include "app/app.h"
#include "audio/audio.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "image_symbols.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#ifdef XBE_PS5_TITLE
#include "../sce.h"
#include "../title.h"
#endif

using namespace gpu;
namespace fs = std::filesystem;

namespace {

constexpr uint32_t kW = 640, kH = 480;
fs::path g_home;

void Say(const char* fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    LOGR("check: %s", text);
    logx::Flush();
#ifdef XBE_PS5_TITLE
    struct {
        char unused[45], message[3075];
    } note{};
    std::snprintf(note.message, sizeof(note.message), "Check: %s", text);
    sceKernelSendNotificationRequest(0, &note, sizeof(note), 0);
#endif
}

uint32_t Alloc(uint32_t bytes) { return mem::AllocContiguous(bytes, 0, 0x7FFFFFFF, 0x1000); }

// a linear surface: 0x12 A8R8G8B8, 0x2E D24S8
Surface MakeSurface(uint32_t format) {
    const uint32_t pitch = kW * 4, data = Alloc(pitch * kH), h = mem::AllocSystem(20);
    std::memset(kernel::HostPtr(data), 0, pitch * kH);
    Surface s;
    s.header = h, s.data = mem::PhysicalFromVirtual(data), s.format = format << 8 | 0x20;
    s.size = (kW - 1) | (kH - 1) << 12 | (pitch / 64 - 1) << 24;
    kernel::W32(h, 0x50001), kernel::W32(h + 4, s.data), kernel::W32(h + 8, 0), kernel::W32(h + 12, s.format), kernel::W32(h + 16, s.size);
    return s;
}

struct Vertex {  // XYZRHW DIFFUSE
    float x, y, z, rhw;
    uint32_t color;
};

State Defaults(const Surface& color, const Surface& depth) {
    State s;
    s.rt = color, s.zs = depth;
    s.viewport = {0, 0, kW, kH, 0, 1};
    auto simple = [&](uint32_t m, uint32_t v) { s.simple[m >> 2] = v; };
    simple(kMColorWriteEnable, 0x01010101), simple(kMZFunc, 0x203), simple(kMAlphaFunc, 0x207), simple(kMStencilFunc, 0x207);
    simple(kMStencilMask, 0xFF), simple(kMStencilWriteMask, 0xFF), simple(kMSrcBlend, 1), simple(kMDestBlend, 0);
    simple(kMBlendOp, 0x8006), simple(kMStencilZFail, 0x1E00), simple(kMStencilPass, 0x1E00), simple(kMShadeMode, 0x1D01);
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
    s.vs_handle = 0x4 | 0x40;
    return s;
}

std::atomic<bool> g_tone{false};
std::atomic<uint32_t> g_sound_blocks{0};

int Run() {
    // the image's code switches three times to a second fiber, which counts at 13200
    std::ifstream f(g_home / "game" / IMAGE_XBE, std::ios::binary);
    std::vector<uint8_t> xbe{std::istreambuf_iterator<char>(f), {}};
    if (xbe.empty()) return Say("the check's own %s is missing", IMAGE_XBE), 1;
    if (!kernel::Boot(std::move(xbe), IMAGE_XBE, (g_home / "game").string(), (g_home / "hdd").string()))
        return Say("FAILED: guest memory or image"), 1;
    for (int i = 0; i < 100 && kernel::R32(0x13200) != 3; i++) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const bool guest = kernel::R32(0x13200) == 3;
    Say(guest ? "1 of 3, memory, threads and fibers work" : "1 of 3 FAILED: the guest thread did not finish");

    auto gpu = CreateBackend();
    if (!gpu->Init(kW, kH)) return Say("2 of 3 FAILED: the Vulkan driver did not start"), 1;
    const Surface color[2] = {MakeSurface(0x12), MakeSurface(0x12)}, depth = MakeSurface(0x2E);
    audio::StartOutput([phase = 0.0](float* out, uint32_t frames) mutable {
        for (uint32_t i = 0; i < frames; i++) {
            phase = std::fmod(phase + 440.0 / 48000, 1.0);
            out[i * 2] = out[i * 2 + 1] = g_tone.load() ? float(0.2 * std::sin(phase * 6.283185307)) : 0.0f;
        }
        g_sound_blocks++;
    });

    const char* limit = std::getenv("XBE_CHECK_FRAMES");
    const uint32_t last = limit ? uint32_t(std::atoi(limit)) : UINT32_MAX;
    const uint32_t back = guest ? 0xFF206030 : 0xFF902020;
    using Clock = std::chrono::steady_clock;
    auto start = Clock::now(), mark = start;
    uint32_t marked = 0;
    float px = 320, py = 400;
    bool ok = true, pad_seen = false, tone_said = false;
    for (uint32_t n = 0; n < last; n++) {
        State s = Defaults(color[n & 1], depth);
        gpu->Clear(s, 0, nullptr, 0xF3, back, 1, 0);
        input::Pad pad = input::Poll(0);
        const bool cross = pad.analog[0] > 30;
        g_tone.store(cross);
        px = std::clamp(px + float(pad.lx) / 32768 * 6, 20.0f, 620.0f), py = std::clamp(py - float(pad.ly) / 32768 * 6, 20.0f, 460.0f);
        Vertex v[7];
        const uint32_t rgb[3] = {0xFFFF0000, 0xFF00FF00, 0xFF0000FF};
        for (int i = 0; i < 3; i++) {
            const float a = float(n % 360) * 0.0174533f + float(i) * 2.0943951f;
            v[i] = {320 + 150 * std::cos(a), 210 + 150 * std::sin(a), 0.5f, 1, rgb[i]};
        }
        const float at[4][2] = {{-15, -15}, {15, -15}, {15, 15}, {-15, 15}};
        for (int i = 0; i < 4; i++) v[3 + i] = {px + at[i][0], py + at[i][1], 0.5f, 1, cross ? 0xFFFFFFFF : 0xFFFFC020};
        static uint32_t buffers[4] = {Alloc(sizeof v), Alloc(sizeof v), Alloc(sizeof v), Alloc(sizeof v)}, headers[4] = {};
        uint32_t& h = headers[n & 3];
        if (!h) h = mem::AllocSystem(20), kernel::W32(h, 1), kernel::W32(h + 4, mem::PhysicalFromVirtual(buffers[n & 3]));
        std::memcpy(kernel::HostPtr(buffers[n & 3]), v, sizeof v);
        s.streams[0] = {h, sizeof(Vertex)};
        gpu->Draw(s, 5, 0, 3, nullptr);  // D3DPT_TRIANGLELIST
        gpu->Draw(s, 8, 3, 4, nullptr);  // D3DPT_QUADLIST
        if (n == 30) {  // what the GPU drew, read back by the CPU
            const uint32_t va = mem::VirtualFromPhysical(color[n & 1].data);
            gpu->Sync(va, 0);
            const uint32_t corner = kernel::R32(va + (5 * kW + 5) * 4), middle = kernel::R32(va + (210 * kW + 320) * 4);
            auto near = [](uint32_t a, uint32_t b) {
                for (int k = 0; k < 24; k += 8)
                    if (std::abs(int(a >> k & 255) - int(b >> k & 255)) > 4) return false;
                return true;
            };
            ok = near(corner, back) && near(middle, 0xFF555555);
            Say("2 of 3%s, the GPU drew %08X and %08X", ok ? "" : " FAILED", corner, middle);
        }
        gpu->Present(color[n & 1]);
        if (pad.connected && !pad_seen) pad_seen = true, Say("3 of 3, controller found. Hold cross for a tone, options to close");
        if (cross && !tone_said) tone_said = true, LOGR("check: cross pressed");
        if (auto now = Clock::now(); now - mark > std::chrono::seconds(5)) {
            LOGR("check: %.1f frames a second, %u sound blocks", (n - marked) / std::chrono::duration<double>(now - mark).count(), g_sound_blocks.load());
            logx::Flush();
            mark = now, marked = n;
        }
        if (pad.buttons & 16 || Clock::now() - start > std::chrono::minutes(5)) break;
    }
    LOGR("check: done, controller %s, %u sound blocks", pad_seen ? "found" : "not found", g_sound_blocks.load());
    logx::Flush();
    return guest && ok ? 0 : 1;
}

}  // namespace

#ifdef XBE_PS5_TITLE
namespace app {
fs::path ExeDir() { return g_home; }
}
#endif

int main(int argc, char** argv) {
    _mm_setcsr(0x1F80);
#ifdef XBE_PS5_TITLE
    (void)argc, (void)argv;
    title::Start();
    g_home = "/app0";
    std::string logs = "/data/scarface/check";
    std::error_code ec;
    fs::create_directories(logs, ec);
    if (ec) logs = "/app0/logs";
    logx::Init(logs, app::kGame.log);
    title::Share(logs);
    if (int rc = Run()) {
        std::this_thread::sleep_for(std::chrono::seconds(8));  // the message stays readable
        return rc;
    }
    return 0;
#else
    g_home = argc > 1 ? argv[1] : ".";
    logx::Init((g_home / "logs").string(), app::kGame.log);
    int rc = Run();
    std::_Exit(rc);
#endif
}
