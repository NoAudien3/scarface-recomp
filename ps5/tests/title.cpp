// title.cpp and the runtime's memory on the payload SDK fork's PC model of the console's memory calls
#include "../crash.h"
#include "../title.h"

#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

#include "cpu/x86_ops.h"
#include "kernel/memory.h"

static int g_failed = 0;
#define CHECK(x) \
    do { \
        if (!(x)) std::printf("line %d: %s\n", __LINE__, #x), g_failed++; \
    } while (0)

static std::atomic<int> g_ran{0};
static void* g_stack[2];

// deeper than the 2 MB a thread gets by itself
__attribute__((noinline)) static int Deep(int n) {
    volatile char frame[0x10000];
    frame[0] = char(n);
    return n ? Deep(n - 1) + frame[0] - char(n) : 1;
}
static void* Work(void* which) {
    g_stack[size_t(which)] = __builtin_frame_address(0);
    g_ran += Deep(700);  // 44 MB
    return nullptr;
}

// a "recompiled" function that reads the guest's address 0x10, and one that calls it
__attribute__((noinline)) X86_FUNC(sub_00012340) { ctx.eax = *reinterpret_cast<volatile uint32_t*>(base + 0x10); }
__attribute__((noinline)) X86_FUNC(sub_00012300) { sub_00012340(ctx, base); ctx.eax++; }
__attribute__((noinline)) X86_FUNC(sub_00012400) { ctx.eax = 0; }
__attribute__((noinline)) static int Endless(int n) {
    volatile char frame[0x800];
    frame[0] = char(n);
    return n ? Endless(n - 1) + frame[0] : 1;
}
static void* Fault(void* how) {
    static X86Context ctx{};
    if (how) sub_00012300(ctx, mem::Base());
    else Endless(1 << 26);  // off the end of its stack
    return nullptr;
}
static std::string Crash(size_t how) {
    std::remove("crash.txt");
    pid_t child = fork();
    if (!child) {
        static const X86FuncMapping funcs[] = {{0x12300, sub_00012300}, {0x12340, sub_00012340}, {0x12400, sub_00012400}, {0, nullptr}};
        crash::Install("crash.txt", funcs);
        title::StartThread(Fault, reinterpret_cast<void*>(how));
        for (;;) usleep(100000);
    }
    int status = 0;
    waitpid(child, &status, 0);
    CHECK(WIFSIGNALED(status));  // it still ends the title
    std::ifstream f("crash.txt");
    std::string text{std::istreambuf_iterator<char>(f), {}};
    std::remove("crash.txt");
    return text;
}

// a "game" that never gets on: one function calls another that waits
__attribute__((noinline)) X86_FUNC(sub_00013000) { usleep(3000); ctx.eax++; }
__attribute__((noinline)) X86_FUNC(sub_00013100) { while (ctx.eax < 1u << 30) sub_00013000(ctx, base); ctx.eax = 1; }
__attribute__((noinline)) X86_FUNC(sub_00013200) { ctx.eax = 0; }
static void* Wait(void*) {
    static X86Context ctx{};
    sub_00013100(ctx, mem::Base());
    return nullptr;
}
static std::string Stuck() {
    std::remove("stuck_stuck.txt");
    pid_t child = fork();
    if (!child) {
        static const X86FuncMapping funcs[] = {{0x13000, sub_00013000}, {0x13100, sub_00013100}, {0x13200, sub_00013200}, {0, nullptr}};
        crash::Install("stuck_crash.txt", funcs);
        title::StartThread(Wait, nullptr);
        usleep(50000);
        crash::Frame(5);   // before the world has been drawn: a menu
        crash::Watch();
        for (int i = 0; i < 50; i++) crash::Frame(500);
        for (int i = 0; i < 39; i++) crash::Frame(12), crash::Watch();
        const bool early = !access("stuck_stuck.txt", F_OK);
        for (int i = 0; i < 80; i++) crash::Frame(12), crash::Watch();
        _exit(early ? 3 : 0);  // the thread went on through all of it
    }
    int status = 0;
    waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    std::ifstream f("stuck_stuck.txt");
    std::string text{std::istreambuf_iterator<char>(f), {}};
    std::remove("stuck_stuck.txt");
    return text;
}

int main() {
    CHECK(mem::Init());
    // first, while there are no threads a fork would lose
    const std::string null = Crash(1), deep = Crash(0);
    CHECK(null.find("the game's address 00000010") != null.npos && null.find("in sub_00012340") != null.npos &&
          null.find("from sub_00012300") != null.npos && null.find("end") != null.npos);
    CHECK(deep.find("signal 11") != deep.npos && deep.find("end") != deep.npos);
    const std::string stuck = Stuck();
    CHECK(stuck.find("from sub_00013100") != stuck.npos && stuck.find("disc: ") != stuck.npos && stuck.find("end") != stuck.npos &&
          stuck.find("report 2") == stuck.npos && stuck.find("did not") == stuck.npos);
    if (g_failed) std::printf("%s--\n", stuck.c_str());
    if (g_failed) std::printf("%s--\n%s", null.c_str(), deep.c_str());
    uint8_t* b = mem::Base();
    // committed memory reads as zeros, also what an earlier use left there
    for (int round = 0; round < 3; round++) {
        CHECK(mem::Commit(0x401000, 0x9000));
        for (uint32_t i = 0x401000; i < 0x40A000; i++) {
            if (b[i]) { CHECK(!"clear"); break; }
        }
        std::memset(b + 0x401000, 0xAB, 0x9000);
        // the rest of the host page stays when a part goes
        mem::Decommit(0x402000, 0x7000);
        CHECK(b[0x401FFF] == 0xAB && b[0x409000] == 0xAB && !mem::IsCommitted(0x404000));
        CHECK(mem::Commit(0x402000, 0x1000));
        CHECK(b[0x402000] == 0 && b[0x401000] == 0xAB);
        mem::Decommit(0x401000, 0x9000);
    }
    CHECK(mem::Commit(0xE0000000, 0x100000) && !b[0xE00FFFFF]);
    // both physical windows show the same memory
    CHECK(!b[mem::kContiguousBase]);
    b[mem::kContiguousBase + 0x1234] = 9;
    CHECK(b[mem::kWriteCombineBase + 0x1234] == 9);
    // one thread after another on the same stack
    for (size_t i = 0; i < 2; i++) {
        CHECK(title::StartThread(Work, reinterpret_cast<void*>(i)));
        while (g_ran != int(i) + 1) sched_yield();
        usleep(20000);  // it has ended
    }
    CHECK(g_ran == 2 && g_stack[0] == g_stack[1]);
    std::printf(g_failed ? "%d title checks failed\n" : "title tests passed\n", g_failed);
    return g_failed != 0;
}
