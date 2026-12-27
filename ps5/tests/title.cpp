// title.cpp and the runtime's memory on the payload SDK fork's PC model of the console's memory calls
#include "../title.h"

#include <sched.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>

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

int main() {
    CHECK(mem::Init());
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
