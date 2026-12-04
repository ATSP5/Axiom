// Axiom — Parallel Runtime (etap 4): wspólna pula wątków z podziałem pracy (work stealing).
// Używają jej: parallel for i funkcje @parallel w kodzie natywnym (backend C++ i LLVM), zapytania .par()
// z lambdami kompilowanymi natywnie, operacje na tensorach i emulacja kerneli GPU na CPU.
#pragma once
#include <cstdint>
#include <functional>

namespace ax::pool {

// Liczba wątków roboczych (razem z wątkiem wywołującym). Domyślnie liczba rdzeni; AXIOM_THREADS=n zmienia.
int workers();
void setWorkers(int n);

// Liczba fragmentów, na które warto podzielić n iteracji (co najmniej 1, najwyżej kMaxChunks).
constexpr int kMaxChunks = 64;
int chunksFor(int64_t n);

// Wykonuje body(k0, k1, chunk) dla `chunks` rozłącznych fragmentów [0, n). Każdy fragment jest wykonywany
// dokładnie raz; wątek wywołujący też pracuje. Fragmenty trafiają do kolejek wątków, a wątek bez pracy
// podkrada fragmenty z kolejek innych. Wywołanie zagnieżdżone (z wnętrza puli) wykonuje się sekwencyjnie.
void parallelFor(int64_t n, int chunks, const std::function<void(int64_t, int64_t, int)>& body);

// Statystyki do diagnostyki: liczba zadań wykonanych przez pulę i fragmentów podkradzionych.
struct Stats { int64_t jobs = 0, chunks = 0, steals = 0; };
Stats stats();

} // namespace ax::pool
