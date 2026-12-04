// Axiom — współprogramy na włóknach (Windows: Fibers, POSIX: ucontext).
// Podstawa leniwych generatorów (yield) i planisty zadań (spawn / async / await).
#pragma once
#include <exception>
#include <functional>
#include <memory>
#include <cstdint>
#include <vector>

namespace ax {

struct Coroutine {
    std::function<void()> fn;
    bool started = false, done = false;
    std::exception_ptr error;
    void* impl = nullptr;   // dane platformy (włókno / kontekst)
    void* caller = nullptr;
    size_t stackSize = 64u << 20;
    explicit Coroutine(std::function<void()> f) : fn(std::move(f)) {}
    ~Coroutine();
};

// Przełącza na współprogram; wraca, gdy ten wywoła coYield() albo się zakończy.
void coResume(Coroutine* c);
// Wywoływane wewnątrz współprogramu: oddaje sterowanie temu, kto go wznowił.
void coYield(Coroutine* c);
// Bieżący współprogram (nullptr = wątek główny).
Coroutine* coCurrent();

} // namespace ax
