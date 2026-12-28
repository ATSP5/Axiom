// Axiom — @cuda: kernele GPU. Tłumaczenie funkcji na CUDA C++ (jit.cpp) i uruchamianie przez sterownik (cuda.cpp).
#pragma once
#include "interp.h"

namespace ax {

// typy parametrów kernela i elementów buforów
enum class GT : uint8_t { Bool, I64, F32, F64, BufF32, BufF64, BufI32, BufI64, BufU8 };

struct CudaGlobal { EnvRef env; int name; GT t; };     // zmienna modułu użyta w kernelu (przekazywana przy uruchomieniu)

struct CudaUnit {
    std::string src;                  // źródło CUDA C++; punkt wejścia: axk(AxG, parametry...)
    std::vector<GT> params;
    std::vector<CudaGlobal> globals;
};

// jit.cpp: false = funkcji nie da się przetłumaczyć (why: powód z numerem linii)
bool cudaTranslate(Interp& I, FunctionObj* f, bool check, CudaUnit& out, std::string& why);

// cuda.cpp
FunctionObj* cudaFunction(const Value& v);             // funkcja @cuda / @device albo nullptr
Value cudaMakeBuffer(Interp& I, const std::string& dtype, Args& a);
void installCuda(Interp& I, const EnvRef& builtins);

} // namespace ax
