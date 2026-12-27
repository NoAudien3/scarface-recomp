#include "crash.h"

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#ifdef __PROSPERO__
#include "ps5platform/context.h"
#include "ps5platform/heap.h"
#else
#include <ucontext.h>
#endif

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/disc.h"
#include "kernel/memory.h"
#include "title.h"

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

// what a thread was doing when it was asked, taken in its own signal handler
constexpr int kAsk = SIGUSR2, kMostLooked = 4096;
struct Look {
    uintptr_t pc[kMostFrames];
    int count;
};
Look g_look;
std::atomic<int> g_look_state{0};  // 1 asked, 2 being answered, 3 answered

bool InGame(uintptr_t pc) { return !g_funcs.empty() && pc >= g_funcs.front().host && pc < g_funcs.back().host; }

void AskHandler(int, siginfo_t*, void* context) {
    const int saved = errno;
    int asked = 1;
    if (g_look_state.compare_exchange_strong(asked, 2)) {
        const auto& m = static_cast<ucontext_t*>(context)->uc_mcontext;
#ifdef __PROSPERO__
        const uintptr_t pc = uintptr_t(m.mc_rip), sp = uintptr_t(m.mc_rsp);
        uintptr_t bp = uintptr_t(m.mc_rbp);
#else
        const uintptr_t pc = uintptr_t(m.gregs[REG_RIP]), sp = uintptr_t(m.gregs[REG_RSP]);
        uintptr_t bp = uintptr_t(m.gregs[REG_RBP]);
#endif
        const uintptr_t end = title::StackEnd(sp);
        int n = 0, game = InGame(pc);
        g_look.pc[n++] = pc;
        while (n < kMostFrames && end && bp >= sp && bp + 16 <= end && !(bp & 7)) {
            const uintptr_t* frame = reinterpret_cast<const uintptr_t*>(bp);
            if (!frame[1]) break;
            game += InGame(frame[1]);
            g_look.pc[n++] = frame[1] - 1;
            if (frame[0] <= bp) break;
            bp = frame[0];
        }
        // code without frame pointers was running: what on the stack looks like the game's return addresses
        if (!game)
            for (uintptr_t at = (sp + 7) & ~uintptr_t(7); n < kMostFrames && end && at + 8 <= end && at < sp + kMostLooked * 8; at += 8)
                if (uintptr_t v = *reinterpret_cast<const uintptr_t*>(at); InGame(v)) g_look.pc[n++] = v - 1;
        g_look.count = n;
        g_look_state.store(3);
    }
    errno = saved;
}

// guest memory, 8 words a line, with what they point to one step on
void Words(uint32_t va, uint32_t count, bool follow) {
    const uint8_t* base = mem::Base();
    for (uint32_t i = 0; i < count; i += 8) {
        if (!mem::IsCommitted(va + i * 4) || !mem::IsCommitted(va + i * 4 + 31)) return;
        uint32_t w[8];
        std::memcpy(w, base + va + i * 4, sizeof(w));
        Line("  %08X: %08X %08X %08X %08X %08X %08X %08X %08X\n", va + i * 4, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
    if (!follow) return;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t p;
        std::memcpy(&p, base + va + i * 4, 4);
        if (p < 0x10000 || (p & 3) || !mem::IsCommitted(p)) continue;
        Line(" at %08X:\n", va + i * 4);
        Words(p, 64, false);
    }
}

std::atomic<uint32_t> g_quiet{0};  // frames in a row with few draws, after many
std::atomic<bool> g_busy{false};   // the 3D world has been drawn since the last report
int g_reports = 0;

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
    struct sigaction ask {};
    ask.sa_sigaction = AskHandler;
    ask.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&ask.sa_mask);
    bad += sigaction(kAsk, &ask, nullptr) != 0;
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

void Frame(uint32_t draws) {
    constexpr uint32_t kWorld = 200, kScreen = 40;
    if (draws > kWorld) g_busy = true;
    if (draws < kScreen && g_busy) g_quiet++;
    else g_quiet = 0;
}

void Watch() {
    constexpr int kSeconds = 40, kMostReports = 6;
    static int quiet = 0;
    static uint32_t last = 0;
    const uint32_t now = g_quiet;
    quiet = now && now >= last ? quiet + 1 : 0;
    last = now;
    if (quiet < kSeconds || g_reports >= kMostReports) return;
    g_busy = false, g_quiet = 0, quiet = 0, last = 0;
    Stuck();
}

void Stuck() {
    constexpr int kLooks = 60;
    std::string path = g_path;
    if (size_t at = path.rfind("_crash.txt"); at != path.npos) path.resize(at);
    path += "_stuck.txt";
    g_file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (g_file < 0) return;
    g_reports++;
    LOGW("a loading screen has lasted 40 seconds: what the game is doing goes to %s", path.c_str());
    Line("report %d\n", g_reports);
    const uint64_t reads = kernel::g_disc_reads, bytes = kernel::g_disc_bytes;
    int index = 0;
    for (pthread_t t : title::Threads()) {
        std::map<std::vector<uintptr_t>, int> seen;
        int silent = 0;
        for (int i = 0; i < kLooks && silent < 3; i++) {
            g_look_state = 1;
            if (pthread_kill(t, kAsk)) break;
            int wait = 0;
            while (g_look_state != 3 && wait++ < 100) ::usleep(1000);
            int asked = 1;
            if (g_look_state == 3) seen[{g_look.pc, g_look.pc + g_look.count}]++;
            else if (g_look_state.compare_exchange_strong(asked, 0)) silent++;
            ::usleep(7000);
        }
        std::vector<std::pair<int, const std::vector<uintptr_t>*>> most;
        for (auto& [pcs, n] : seen) most.push_back({n, &pcs});
        std::sort(most.begin(), most.end(), [](auto& a, auto& b) { return a.first > b.first; });
        Line("thread %d: %zu different places%s\n", index++, most.size(), silent ? ", did not always answer" : "");
        for (size_t i = 0; i < std::min<size_t>(most.size(), 12); i++) {
            Line(" %d times\n", most[i].first);
            for (size_t k = 0; k < most[i].second->size(); k++) Where(k ? "from" : "in", (*most[i].second)[k]);
        }
    }
    Line("disc: %llu reads, %llu bytes before; %llu reads, %llu bytes during\n", (unsigned long long)reads, (unsigned long long)bytes,
         (unsigned long long)(kernel::g_disc_reads - reads), (unsigned long long)(kernel::g_disc_bytes - bytes));
    // what the game's loading manager uses: it, and what it waits for
    if (mem::Base()) {
        Words(0x0044DF80, 16, true);
        Words(0x00491F80, 48, false);
        Words(0x004879E0, 8, true);
        Words(0x0048A9D0, 8, true);
        Words(0x003D1E90, 8, true);
    }
    Line("end\n");
    ::fsync(g_file);
    ::close(g_file);
    g_file = -1;
}

void Memory() {
#ifdef __PROSPERO__
    struct ps5_heap_stats h {};
    ps5_heap_stats(&h);
    LOGR("memory: the title's own %zu MB, %zu MB at most, %llu refused", h.mapped_bytes >> 20, h.peak_bytes >> 20, h.libc_fallbacks);
#endif
}

}  // namespace crash
