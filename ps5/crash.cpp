#include "crash.h"

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef __PROSPERO__
#include "ps5platform/context.h"
#include "ps5platform/heap.h"
#else
#include <ucontext.h>
#endif

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/memory.h"

namespace crash {
namespace {

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
constexpr int kMostFrames = 48;
constexpr uintptr_t kLongestFrame = 16u << 20, kLongestFunction = 1u << 20;

struct Func {
    uintptr_t host;
    uint32_t guest;
};
std::vector<Func> g_funcs;  // by host address; never changed once the handlers are there
char g_path[512];
int g_file = -1;
std::atomic<bool> g_crashed{false};

void Line(const char* fmt, ...) {
    char s[256];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(s, sizeof(s), fmt, ap);
    va_end(ap);
    n = std::min(n, int(sizeof(s)) - 1);
    if (n > 0 && ::write(g_file, s, size_t(n)) < 0) return;
}

// where host code is: in a function of the game, or how far from this one in the port or the driver
void Where(const char* what, uintptr_t pc) {
    auto f = std::upper_bound(g_funcs.begin(), g_funcs.end(), pc, [](uintptr_t a, const Func& b) { return a < b.host; });
    const long from_here = long(pc) - long(reinterpret_cast<uintptr_t>(&Install));
    if (f != g_funcs.begin() && pc - (f - 1)->host < kLongestFunction && f != g_funcs.end())
        Line("  %s sub_%08X+%lX (%+ld)\n", what, (f - 1)->guest, (unsigned long)(pc - (f - 1)->host), from_here);
    else
        Line("  %s the port or the driver (%+ld)\n", what, from_here);
}

void Handler(int sig, siginfo_t* info, void* context) {
    if (g_crashed.exchange(true)) return;  // SA_RESETHAND: the same fault again ends the title
    g_file = ::open(g_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (g_file < 0) return;
    const auto& m = static_cast<ucontext_t*>(context)->uc_mcontext;
#ifdef __PROSPERO__
    const uintptr_t pc = uintptr_t(m.mc_rip), sp = uintptr_t(m.mc_rsp);
    uintptr_t bp = uintptr_t(m.mc_rbp);
#else
    const uintptr_t pc = uintptr_t(m.gregs[REG_RIP]), sp = uintptr_t(m.gregs[REG_RSP]);
    uintptr_t bp = uintptr_t(m.gregs[REG_RBP]);
#endif
    const uintptr_t at = reinterpret_cast<uintptr_t>(info->si_addr), base = reinterpret_cast<uintptr_t>(mem::Base());
    Line("signal %d code %d at host %lX\n", sig, info->si_code, (unsigned long)at);
    if (sig != SIGABRT && base && at >= base && at - base < (uintptr_t(1) << 32)) Line("  the game's address %08lX\n", (unsigned long)(at - base));
    Where("in", pc);
    // the callers, by frame pointers; should one be bad, what is above is written already
    for (int i = 0; i < kMostFrames && bp >= sp && bp - sp < kLongestFrame * 4 && !(bp & 7); i++) {
        const uintptr_t* frame = reinterpret_cast<const uintptr_t*>(bp);
        const uintptr_t next = frame[0], back = frame[1];
        if (!back) break;
        Where("from", back - 1);
        if (next <= bp || next - bp > kLongestFrame) break;
        bp = next;
    }
    Line("end\n");
    ::fsync(g_file);
}

}  // namespace

void Install(const std::string& file, const X86FuncMapping* funcs) {
    std::snprintf(g_path, sizeof(g_path), "%s", file.c_str());
    for (; funcs->host; funcs++) g_funcs.push_back({reinterpret_cast<uintptr_t>(funcs->host), uint32_t(funcs->guest)});
    std::sort(g_funcs.begin(), g_funcs.end(), [](const Func& a, const Func& b) { return a.host < b.host; });
    ThreadStack();
    struct sigaction a {};
    a.sa_sigaction = Handler;
    a.sa_flags = SA_SIGINFO | SA_ONSTACK | int(SA_RESETHAND);
    sigemptyset(&a.sa_mask);
    int bad = 0;
    for (int s : kSignals) bad += sigaction(s, &a, nullptr) != 0;
    LOGR("crash: faults go to %s, %zu functions, %d signals refused", g_path, g_funcs.size(), bad);
}

void ThreadStack() {
    constexpr size_t kSize = 64 << 10;
    static thread_local void* own = nullptr;
    if (own || !g_path[0]) return;
    stack_t s{};
    s.ss_sp = decltype(s.ss_sp)(own = std::malloc(kSize)), s.ss_size = kSize;
    if (sigaltstack(&s, nullptr)) LOGW("crash: no stack for this thread's faults");
}

void Memory() {
#ifdef __PROSPERO__
    struct ps5_heap_stats h {};
    ps5_heap_stats(&h);
    LOGR("memory: the title's own %zu MB, %zu MB at most, %llu refused", h.mapped_bytes >> 20, h.peak_bytes >> 20, h.libc_fallbacks);
#endif
}

}  // namespace crash
