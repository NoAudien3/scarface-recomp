// The port as an installed title, on the platform layer of the PS5 payload SDK fork that the Vulkan driver is built with
#include "title.h"

#include "crash.h"

#include <pthread.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include "core/log.h"
#include "ps5platform/kernel.h"
#include "ps5platform/shm.h"

#ifdef __PROSPERO__
#include <cerrno>
#include <filesystem>

#include "ps5platform/klog.h"
#include "ps5platform/libc.h"
#include "sce.h"
extern "C" int sceSystemServiceLoadExec(const char* path, const char* const* argv);
extern "C" int sceKernelUsleep(unsigned);
#endif

namespace title {

namespace {

constexpr size_t kPage = 0x4000;
constexpr size_t kThreadStack = 64u << 20;  // recompiled code nests host frames as deep as the guest's calls
constexpr int kReadWrite = PS5_SHM_READ | PS5_SHM_WRITE;

ps5_shm g_ram;
uint8_t* g_base = nullptr;

struct GuestThread {
    pthread_t thread;
    void* stack;
    void* (*fn)(void*);
    void* arg;
    std::atomic<bool> ended{false};
};
std::mutex g_lock;
std::vector<GuestThread*> g_threads;

struct Range {
    std::atomic<uintptr_t> from{0}, to{0};
};
Range g_stacks[256];
std::atomic<size_t> g_stack_count{0};

void* RunThread(void* p) {
    auto* t = static_cast<GuestThread*>(p);
    crash::ThreadStack();
    t->fn(t->arg);
    t->ended.store(true);
    return nullptr;
}

}  // namespace

uint8_t* ReserveGuest(uint32_t window_a, uint32_t window_b, uint32_t window_size) {
    constexpr size_t kSize = size_t(1) << 32;
    // where the platform layer's measurements found room for guest memory, away from the GPU's addresses
    void* const hint = reinterpret_cast<void*>(0x1000000000ull);
    void *base = nullptr, *view = nullptr;
    int rc = ps5_shm_create(kSize, &g_ram);
    if (!rc) rc = ps5_vrange_reserve(kSize, hint, 0, &base);
    g_base = static_cast<uint8_t*>(base);
    for (uint32_t window : {window_a, window_b})
        if (!rc) rc = ps5_shm_map(&g_ram, window_a, window_size, g_base + window, kReadWrite, PS5_SHM_FIXED, &view);
    if (!rc) {
        std::memset(g_base + window_a, 0, window_size);  // direct memory is not cleared when it is handed out
        return g_base;
    }
    LOGE("title: no guest memory (%08X)", unsigned(rc));
    return nullptr;
}

bool MapGuest(uint64_t from, uint64_t to) {
    void* view;
    int rc = ps5_shm_map(&g_ram, from, to - from, g_base + from, kReadWrite, PS5_SHM_FIXED, &view);
    if (rc) LOGE("title: mapping guest %08llX failed (%08X)", (unsigned long long)from, unsigned(rc));
    return !rc;
}

void UnmapGuest(uint64_t from, uint64_t to) {
    if (int rc = ps5_shm_unmap(g_base + from, to - from, PS5_SHM_KEEP_RESERVED))
        LOGE("title: unmapping guest %08llX failed (%08X)", (unsigned long long)from, unsigned(rc));
}

void* NewStack(size_t size) {
    ps5_shm ram;
    void *range = nullptr, *view = nullptr;
    int rc = ps5_shm_create(size, &ram);
    if (!rc) rc = ps5_vrange_reserve(size + kPage, nullptr, 0, &range);
    if (!rc) rc = ps5_shm_map(&ram, 0, size, static_cast<uint8_t*>(range) + kPage, kReadWrite, PS5_SHM_FIXED, &view);
    if (!rc) {
        if (size_t i = g_stack_count++; i < std::size(g_stacks))
            g_stacks[i].from = reinterpret_cast<uintptr_t>(view), g_stacks[i].to = reinterpret_cast<uintptr_t>(view) + size;
        return view;
    }
    LOGE("title: no memory for a stack (%08X)", unsigned(rc));
    if (range) ps5_vrange_release(range, size + kPage);
    if (ram.bytes) ps5_shm_destroy(&ram);
    return nullptr;
}

uintptr_t StackEnd(uintptr_t at) {
    for (size_t i = 0; i < std::min(g_stack_count.load(), std::size(g_stacks)); i++)
        if (uintptr_t to = g_stacks[i].to; at < to && at >= g_stacks[i].from) return to;
    return 0;
}

std::vector<pthread_t> Threads() {
    std::lock_guard<std::mutex> lock(g_lock);
    std::vector<pthread_t> all;
    for (GuestThread* t : g_threads)
        if (!t->ended.load()) all.push_back(t->thread);
    return all;
}

bool StartThread(void* (*fn)(void*), void* arg) {
    std::lock_guard<std::mutex> lock(g_lock);
    GuestThread* t = nullptr;
    for (GuestThread* old : g_threads) {
        if (!old->ended.load()) continue;
        pthread_join(old->thread, nullptr);  // its last instructions still ran on the stack
        t = old;
        break;
    }
    if (!t) {
        void* stack = NewStack(kThreadStack);
        if (!stack) return false;
        t = g_threads.emplace_back(new GuestThread);
        t->stack = stack;
    }
    t->fn = fn, t->arg = arg;
    t->ended.store(false);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, t->stack, kThreadStack);
    int rc = pthread_create(&t->thread, &attr, RunThread, t);
    pthread_attr_destroy(&attr);
    if (!rc) return true;
    LOGE("title: no thread (%d)", rc);
    // its stack is lost: the entry must not be joined again
    std::erase(g_threads, t);
    delete t;
    return false;
}

#ifdef __PROSPERO__

void Start() {
    ps5_klog_capture_stderr("scarface: ");
    sceSystemServiceHideSplashScreen();
}

void Share(const std::string& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::permissions(dir, fs::perms(0777), ec);
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        fs::permissions(it->path(), fs::perms(it->is_directory(e) ? 0777 : 0666), e);
    }
}

void Quit() {
    logx::Flush();
    sceSystemServiceLoadExec("exit", nullptr);
    for (;;) sceKernelUsleep(100000);  // the shell closes the title soon after
}

void Restart() {
    logx::Flush();
    static const char* const argv[] = {nullptr};
    int rc = sceSystemServiceLoadExec("/app0/eboot.bin", argv);
    LOGE("title: restarting failed (%08X)", unsigned(rc));
    if (rc < 0) Quit();
    for (;;) sceKernelUsleep(100000);
}

// PS5_Vulkan's start code calls this when main returns
extern "C" void catchReturnFromMain(int) { Quit(); }

// functions no system library gives a title, which libc++ and the driver ask for by name: package.sh binds them
extern "C" {
ssize_t title_readlink(const char*, char*, size_t) { return errno = EINVAL, -1; }  // not a link
int title_link(const char*, const char*) { return errno = EPERM, -1; }
int title_symlink(const char*, const char*) { return errno = EPERM, -1; }
long title_pathconf(const char*, int) { return errno = EINVAL, -1; }
int title_mkstemp(char* name) { return ps5_mkstemps(name, 0); }
}

#endif

}  // namespace title
