// Axiom — współprogramy na włóknach.
#ifdef __APPLE__      // ucontext na macOS wymaga tych definicji przed pierwszym nagłówkiem
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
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

// Utworzenie włókna kosztuje kilkanaście mikrosekund, więc po zakończeniu współprogramu włókno czeka w puli
// na następny. coro == nullptr: włókno jest wolne.
struct Fiber { LPVOID handle = nullptr; Coroutine* coro = nullptr; size_t stackSize = 0; };
static thread_local std::vector<Fiber*> g_idle;
constexpr size_t kMaxIdle = 64;

static VOID CALLBACK fiberEntry(LPVOID p) {
    auto* self = static_cast<Fiber*>(p);
    for (;;) {
        Coroutine* c = self->coro;
        try {
            c->fn();
        } catch (...) {
            c->error = std::current_exception();
        }
        c->done = true;
        LPVOID back = c->caller;
        if (g_idle.size() < kMaxIdle) {
            c->impl = nullptr;
            self->coro = nullptr;
            g_idle.push_back(self);
        }
        SwitchToFiber(back);      // włókno spoza puli usunie ~Coroutine
    }
}

void coResume(Coroutine* c) {
    if (c->done) return;
    if (!g_threadFiber) {
        g_threadFiber = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        if (!g_threadFiber) g_threadFiber = GetCurrentFiber();
    }
    if (!c->impl) {
        Fiber* f = nullptr;
        if (!g_idle.empty() && g_idle.back()->stackSize == c->stackSize) { f = g_idle.back(); g_idle.pop_back(); }
        else {
            f = new Fiber();
            f->stackSize = c->stackSize;
            f->handle = CreateFiberEx(256 * 1024, c->stackSize, FIBER_FLAG_FLOAT_SWITCH, fiberEntry, f);
            if (!f->handle) { delete f; throw std::bad_alloc(); }
        }
        f->coro = c;
        c->impl = f;
    }
    Coroutine* prev = g_current;
    c->caller = GetCurrentFiber();
    c->started = true;
    g_current = c;
    SwitchToFiber(static_cast<Fiber*>(c->impl)->handle);
    g_current = prev;
}

void coYield(Coroutine* c) { SwitchToFiber(c->caller); }

Coroutine::~Coroutine() {
    auto* f = static_cast<Fiber*>(impl);
    if (f && f->handle != GetCurrentFiber()) { DeleteFiber(f->handle); delete f; }
}

#else

struct UCtx {
    ucontext_t ctx;
    ucontext_t* back = nullptr;
    void* stack = nullptr;
    size_t size = 0;
    Coroutine* coro = nullptr;      // nullptr = stos czeka w puli na następny współprogram
};
static thread_local std::vector<UCtx*> g_idle;
constexpr size_t kMaxIdle = 64;

static void ucEntry(unsigned lo, unsigned hi) {
    auto* self = reinterpret_cast<UCtx*>(((uintptr_t)hi << 32) | (uintptr_t)lo);
    for (;;) {
        Coroutine* c = self->coro;
        try {
            c->fn();
        } catch (...) {
            c->error = std::current_exception();
        }
        c->done = true;
        if (g_idle.size() < kMaxIdle) {
            c->impl = nullptr;
            self->coro = nullptr;
            g_idle.push_back(self);
        }
        swapcontext(&self->ctx, self->back);
    }
}

void coResume(Coroutine* c) {
    if (c->done) return;
    auto* u = static_cast<UCtx*>(c->impl);
    if (!u && !g_idle.empty() && g_idle.back()->size == c->stackSize) {
        u = g_idle.back();
        g_idle.pop_back();
        u->coro = c;
        c->impl = u;
    }
    if (!u) {
        u = new UCtx();
        u->size = c->stackSize;
        u->coro = c;
        u->stack = mmap(nullptr, u->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (u->stack == MAP_FAILED) { delete u; throw std::bad_alloc(); }
        getcontext(&u->ctx);
        u->ctx.uc_stack.ss_sp = u->stack;
        u->ctx.uc_stack.ss_size = u->size;
        u->ctx.uc_link = nullptr;
        uintptr_t p = (uintptr_t)u;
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
