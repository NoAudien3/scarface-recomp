#pragma once
// The system calls this port makes. Signatures and constants as used by the ps5-payload-dev SDL port (zlib licence,
// https://github.com/ps5-payload-dev/SDL).
#include <cstddef>
#include <cstdint>

struct kevent;

struct SceVideoBuffer {
    void* data;
    uint64_t reserved[3];
};
struct SceVideoAttribute {
    uint8_t bytes[80];
};

struct ScePadData {
    uint32_t buttons;
    uint8_t lx, ly, rx, ry, l2, r2;
    uint16_t pad0;
    float orientation[4], velocity[3], acceleration[3];
    uint8_t touch[24];
    uint8_t connected;
    uint64_t timestamp;
    uint8_t ext[16];
    uint8_t count;
    uint8_t reserved[15];
    uint8_t slack[64];  // a longer report from a newer firmware must not run over
};
static_assert(offsetof(ScePadData, connected) == 76 && offsetof(ScePadData, timestamp) == 80);
struct ScePadVibration {
    uint8_t large, small;
};

extern "C" {
int sceSystemServiceHideSplashScreen();
int sceKernelSendNotificationRequest(int, void*, size_t, int);
int sceKernelAllocateMainDirectMemory(size_t, size_t, int, intptr_t*);
int sceKernelMapDirectMemory(void**, size_t, int, int, intptr_t, size_t);
int sceKernelCreateEqueue(struct kevent**, const char*);
int sceKernelWaitEqueue(struct kevent*, struct kevent*, int, int*, unsigned*);
int sceVideoOutOpen(int, int, int, const void*);
int sceVideoOutAddFlipEvent(struct kevent*, int, void*);
int sceVideoOutSetFlipRate(int, int);
int sceVideoOutSubmitFlip(int, int, uint32_t, int64_t);
void sceVideoOutSetBufferAttribute2(SceVideoAttribute*, uint64_t, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t, uint64_t);
int sceVideoOutRegisterBuffers2(int, int, int, SceVideoBuffer*, int, SceVideoAttribute*, int, void*);

int sceAudioOutInit();
int sceAudioOutOpen(int, int, int, uint32_t, uint32_t, uint32_t);
int sceAudioOutOutput(int, const void*);

int sceUserServiceInitialize(void*);
int sceUserServiceGetInitialUser(int*);
int sceUserServiceGetLoginUserIdList(int[4]);
int scePadInit();
int scePadOpen(int, int, int, void*);
int scePadClose(int);
int scePadReadState(int, ScePadData*);
int scePadSetVibrationMode(int, int);
int scePadSetVibration(int, const ScePadVibration*);
}
