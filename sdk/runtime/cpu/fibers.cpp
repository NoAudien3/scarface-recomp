// Cooperative guest fibers.
//
// The game runs several guest threads' worth of work as cooperative fibers on one host thread. The switch function
// (sub_003094E8 in Scarface) saves esp into the current descriptor, loads esp from the target descriptor, pops the
// target's callee saved registers and returns. On the real console that return lands in a different guest stack.
//
// Recompiled code mirrors the guest call chain with host frames, so switching only ctx.esp would leave the host
// return address pointing back into the switch function's C++ caller. Instead each guest descriptor gets a host
// fiber. Switching guest stacks switches host stacks too, which keeps every fiber's recompiled call chain intact.
//
// The recompiler detects the switch function and replaces its ret with x86_pivot_ret. At that ret ctx.esp is already
// the target stack, ctx.eax is the target descriptor and ctx.ecx the source descriptor.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#ifdef XBE_PS5_TITLE
#include "title.h"
#endif
#endif

#include <cstdint>
#include <unordered_map>

#include "core/log.h"
#include "cpu/x86_ops.h"

namespace dispatch {
X86Func* Find(uint32_t guest);
}

namespace {

// Host frames are larger than the guest's, and a fiber can be suspended as deep as its guest stack allows.
constexpr size_t kFiberStack = 8u << 20;

#ifndef _WIN32
// System V x86-64 host fibers for Linux and the PS5: a fiber is its saved stack pointer. The switch keeps what the ABI
// says a call preserves: rbx, rbp, r12-r15, the SSE control bits and the x87 control word.
extern "C" void x86_host_switch(void** save_sp, void* load_sp);
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".type x86_host_switch,@function\n"
    "x86_host_switch:\n"
    "  pushq %rbp\n  pushq %rbx\n  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
    "  subq $8, %rsp\n  stmxcsr (%rsp)\n  fnstcw 4(%rsp)\n"
    "  movq %rsp, (%rdi)\n"
    "  movq %rsi, %rsp\n"
    "  ldmxcsr (%rsp)\n  fldcw 4(%rsp)\n  addq $8, %rsp\n"
    "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n  popq %rbx\n  popq %rbp\n"
    "  retq\n"
    ".size x86_host_switch,.-x86_host_switch\n");
#define CALLBACK
#endif

struct FiberState {
    uint32_t desc = 0;       // guest descriptor address
    uint32_t entry = 0;      // first guest address of a new fiber; always the trampoline
    X86Context* ctx = nullptr;
    uint8_t* base = nullptr;
    bool started = false;    // the host fiber has run, so a switch to it resumes a host stack
    void* handle = nullptr;  // CreateFiber/ConvertThreadToFiber handle, elsewhere the saved stack pointer
};

thread_local std::unordered_map<uint32_t, FiberState*> g_fibers;
thread_local FiberState* g_current = nullptr;

void CALLBACK FiberEntry(void* param) {
    FiberState* s = static_cast<FiberState*>(param);
    g_current = s;
    LOGI("fiber %08X starts at %08X (esp %08X)", s->desc, s->entry, s->ctx->esp);
    if (X86Func* f = dispatch::Find(s->entry)) f(*s->ctx, s->base);
    x86_trap(*s->ctx, s->entry, "guest fiber function returned");
}

#ifndef _WIN32
// the first switch to a fiber returns here, with g_current already set to it
void FiberStart() { FiberEntry(g_current); }

// a stack with an unmapped page below it, holding the frame x86_host_switch pops
void* NewHostFiber() {
#ifdef XBE_PS5_TITLE
    void* m = title::NewStack(kFiberStack);
    if (!m) return nullptr;
    auto* sp = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(m) + kFiberStack);
#else
    constexpr size_t kGuard = 0x4000;  // the PS5's page size, a multiple of Linux's
    void* m = mmap(nullptr, kFiberStack + kGuard, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return nullptr;
    mprotect(m, kGuard, PROT_NONE);
    auto* sp = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(m) + kGuard + kFiberStack);
#endif
    *--sp = 0;  // FiberStart's return address, never used; leaves the stack aligned as after a call
    *--sp = reinterpret_cast<uint64_t>(&FiberStart);
    for (int i = 0; i < 6; i++) *--sp = 0;
    uint32_t mxcsr;
    uint16_t fcw;
    __asm__ volatile("stmxcsr %0\n fnstcw %1" : "=m"(mxcsr), "=m"(fcw));
    *--sp = uint64_t(mxcsr) | uint64_t(fcw) << 32;
    return sp;
}
#endif

// the first switch on a host thread: make the thread itself a fiber so guest fibers can switch back to it
void EnsureCurrent(X86Context& ctx, uint8_t* base) {
    if (g_current) return;
    void* handle = nullptr;  // elsewhere set when the thread switches away
#ifdef _WIN32
    handle = ConvertThreadToFiber(nullptr);
    if (!handle) {
        DWORD err = GetLastError();
        if (err == ERROR_ALREADY_FIBER) handle = GetCurrentFiber();
        if (!handle) {
            LOGE("fiber: ConvertThreadToFiber failed (%lu)", (unsigned long)err);
            x86_trap(ctx, 0, "ConvertThreadToFiber failed");
        }
    }
#endif
    FiberState* s = new FiberState;
    s->desc = ctx.ecx;  // the source descriptor at the pivot is the current guest fiber
    s->ctx = &ctx;
    s->base = base;
    s->started = true;
    s->handle = handle;
    if (s->desc) g_fibers[s->desc] = s;
    g_current = s;
    LOGI("fiber %08X is the host thread", s->desc);
}

FiberState* EnsureFiber(uint32_t desc, X86Context& ctx, uint8_t* base) {
    auto it = g_fibers.find(desc);
    if (it != g_fibers.end()) return it->second;
    if (!desc) {
        LOGE("fiber: switch to descriptor 0 from %08X", g_current ? g_current->desc : 0);
        x86_trap(ctx, 0, "switch to a null fiber descriptor");
    }
    FiberState* s = new FiberState;
    s->desc = desc;
    s->ctx = &ctx;
    s->base = base;
#ifdef _WIN32
    s->handle = CreateFiber(kFiberStack, FiberEntry, s);
#else
    s->handle = NewHostFiber();
#endif
    if (!s->handle) {
        LOGE("fiber: no host fiber for %08X", desc);
        x86_trap(ctx, 0, "CreateFiber failed");
    }
    g_fibers[desc] = s;
    LOGI("fiber %08X created", desc);
    return s;
}

}  // namespace

void x86_pivot_ret(X86Context& ctx, uint8_t* base, int n) {
    EnsureCurrent(ctx, base);
    // the switch function has already loaded the target stack; finish its `ret n`
    const uint32_t target = X86_MEM32(ctx.esp);
    ctx.esp += uint32_t(4 + n);
    FiberState* self = g_current;
    FiberState* dst = EnsureFiber(ctx.eax, ctx, base);
    if (dst == self) return;
    dst->ctx = &ctx;
    dst->base = base;
    if (!dst->started) {
        // a brand new fiber starts at the return address its initial frame was built with (the trampoline)
        dst->entry = target;
        dst->started = true;
    }
    g_current = dst;
#ifdef _WIN32
    SwitchToFiber(dst->handle);
#else
    x86_host_switch(&self->handle, dst->handle);
#endif
    // another fiber switched back: g_current is self again and ctx already holds this fiber's restored state
}
