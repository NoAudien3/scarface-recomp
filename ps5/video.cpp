// frames to the TV through libSceVideoOut
#include "video.h"

#include <sys/types.h>
#include <sys/event.h>

#include <vector>

#include "core/log.h"
#include "sce.h"
#include "tiling.h"

namespace video {

namespace {
constexpr size_t kBufferSize = 0x2000000;  // each, more than a 1080p frame's tiles
static_assert(tiling::BufferPixels(kWidth, kHeight) * 4 <= kBufferSize);
int g_handle = -1;
struct kevent* g_queue = nullptr;
SceVideoBuffer g_buffers[2] = {};
uint64_t g_frame = 0;

bool Check(const char* what, int rc) {
    if (rc) LOGE("video: %s failed (%08X)", what, unsigned(rc));
    return rc == 0;
}
}  // namespace

bool Open() {
    sceSystemServiceHideSplashScreen();
    g_handle = sceVideoOutOpen(0xFF, 0, 0, nullptr);
    if (g_handle < 0) {
        LOGE("video: sceVideoOutOpen failed (%08X)", unsigned(g_handle));
        return false;
    }
    intptr_t phys = 0;
    void* at = nullptr;
    SceVideoAttribute attr{};
    // 0x33: read and write for the CPU and the GPU
    if (!Check("allocate", sceKernelAllocateMainDirectMemory(kBufferSize * 2, 0x20000, 3, &phys)) ||
        !Check("map", sceKernelMapDirectMemory(&at, kBufferSize * 2, 0x33, 0, phys, 0x20000)))
        return false;
    g_buffers[0].data = at;
    g_buffers[1].data = static_cast<uint8_t*>(at) + kBufferSize;
    if (!Check("event queue", sceKernelCreateEqueue(&g_queue, "flip queue")) ||
        !Check("flip event", sceVideoOutAddFlipEvent(g_queue, g_handle, nullptr)) ||
        !Check("flip rate", sceVideoOutSetFlipRate(g_handle, 0)))
        return false;
    sceVideoOutSetBufferAttribute2(&attr, 0x8000000022000000ull, 0, kWidth, kHeight, 0, 0, 0);  // R8G8B8A8, tiled
    return Check("register buffers", sceVideoOutRegisterBuffers2(g_handle, 0, 0, g_buffers, 2, &attr, 0, nullptr));
}

void Show(const uint32_t* px, uint32_t w, uint32_t h, bool widescreen) {
    static const tiling::Map map(kWidth, kHeight);
    const uint32_t out_w = widescreen ? kWidth : kHeight * 4 / 3, left = (kWidth - out_w) / 2;
    std::vector<uint32_t> src_x(out_w);
    for (uint32_t x = 0; x < out_w; x++) src_x[x] = uint32_t(uint64_t(x) * w / out_w);
    const int buffer = int(g_frame % 2);
    auto* out = static_cast<uint32_t*>(g_buffers[buffer].data);
    for (uint32_t y = 0; y < kHeight; y++) {
        const uint32_t* row = px + size_t(uint64_t(y) * h / kHeight) * w;
        for (uint32_t x = 0; x < kWidth; x++)
            out[map.At(x, y)] = x - left < out_w ? row[src_x[x - left]] : 0xFF000000;
    }
    if (!Check("flip", sceVideoOutSubmitFlip(g_handle, buffer, 1, int64_t(g_frame)))) return;
    struct kevent ev;
    int n = 0;
    sceKernelWaitEqueue(g_queue, &ev, 1, &n, nullptr);
    g_frame++;
}

}  // namespace video
