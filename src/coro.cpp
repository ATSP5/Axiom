// Axiom — współprogramy na włóknach.
#if defined(__APPLE__)
// macOS: <ucontext.h> wymaga _XOPEN_SOURCE (inaczej #error), a _DARWIN_C_SOURCE przywraca MAP_ANONYMOUS
// i MAP_NORESERVE z <sys/mman.h>, które _XOPEN_SOURCE ukrywa. Musi być przed pierwszym nagłówkiem systemowym.
#define _XOPEN_SOURCE 600
#define _DARWIN_C_SOURCE 1
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // ucontext jest na macOS oznaczony jako przestarzały
#endif
#include "coro.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <ucontext.h>
#endif

namespace ax {

static thread_local Coroutine* g_current = nullptr;

Coroutine* coCurrent() { return g_current; }

#ifdef _WIN32

static thread_local LPVOID g_threadFiber = nullptr;

static VOID CALLBACK fiberEntry(LPVOID p) {
    auto* c = static_cast<Coroutine*>(p);
    try {
        c->fn();
    } catch (...) {
        c->error = std::current_exception();
    }
    c->done = true;
    SwitchToFiber(c->caller);
}

void coResume(Coroutine* c) {
    if (c->done) return;
    if (!g_threadFiber) {
        g_threadFiber = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        if (!g_threadFiber) g_threadFiber = GetCurrentFiber();
    }
    if (!c->impl) {
        c->impl = CreateFiberEx(256 * 1024, c->stackSize, FIBER_FLAG_FLOAT_SWITCH, fiberEntry, c);
        if (!c->impl) throw std::bad_alloc();
    }
    Coroutine* prev = g_current;
    c->caller = GetCurrentFiber();
    c->started = true;
    g_current = c;
    SwitchToFiber(c->impl);
    g_current = prev;
}

void coYield(Coroutine* c) { SwitchToFiber(c->caller); }

Coroutine::~Coroutine() {
    if (impl && impl != GetCurrentFiber()) DeleteFiber(impl);
}

#else

struct UCtx {
    ucontext_t ctx;
    ucontext_t* back = nullptr;
    void* stack = nullptr;
    size_t size = 0;
};

static void ucEntry(unsigned lo, unsigned hi) {
    auto* c = reinterpret_cast<Coroutine*>(((uintptr_t)hi << 32) | (uintptr_t)lo);
    try {
        c->fn();
    } catch (...) {
        c->error = std::current_exception();
    }
    c->done = true;
    swapcontext(&static_cast<UCtx*>(c->impl)->ctx, static_cast<UCtx*>(c->impl)->back);
}

void coResume(Coroutine* c) {
    if (c->done) return;
    auto* u = static_cast<UCtx*>(c->impl);
    if (!u) {
        u = new UCtx();
        u->size = c->stackSize;
        u->stack = mmap(nullptr, u->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (u->stack == MAP_FAILED) { delete u; throw std::bad_alloc(); }
        getcontext(&u->ctx);
        u->ctx.uc_stack.ss_sp = u->stack;
        u->ctx.uc_stack.ss_size = u->size;
        u->ctx.uc_link = nullptr;
        uintptr_t p = (uintptr_t)c;
        makecontext(&u->ctx, (void (*)())ucEntry, 2, (unsigned)(p & 0xffffffffu), (unsigned)(p >> 32));
        c->impl = u;
    }
    ucontext_t here;
    u->back = &here;
    Coroutine* prev = g_current;
    c->started = true;
    g_current = c;
    swapcontext(&here, &u->ctx);
    g_current = prev;
}

void coYield(Coroutine* c) {
    auto* u = static_cast<UCtx*>(c->impl);
    swapcontext(&u->ctx, u->back);
}

Coroutine::~Coroutine() {
    if (auto* u = static_cast<UCtx*>(impl)) {
        munmap(u->stack, u->size);
        delete u;
    }
}

#endif

} // namespace ax
