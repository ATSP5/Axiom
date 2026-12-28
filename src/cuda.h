// Axiom — @cuda: kernele GPU. Tłumaczenie funkcji na CUDA C++ (jit.cpp) i uruchamianie przez sterownik (cuda.cpp).
#pragma once
#include "interp.h"
#include <functional>

namespace ax {

// typy parametrów kernela i elementów buforów
enum class GT : uint8_t { Bool, I64, F32, F64, BufF32, BufF64, BufI32, BufI64, BufU8,
                          Ten0 = 16 /* tensor: Ten0 + typ * 4 + wymiary - 1; typ: f32, f64, i32, i64, u8, bool */ };

struct CudaGlobal { EnvRef env; int name; GT t; };     // zmienna modułu użyta w kernelu (przekazywana przy uruchomieniu)

struct CudaUnit {
    std::string src;                  // źródło CUDA C++; punkt wejścia: axk(AxG, parametry...)
    std::vector<GT> params;
    std::vector<CudaGlobal> globals;
};

// jit.cpp: false = funkcji nie da się przetłumaczyć (why: powód z numerem linii)
bool cudaTranslate(Interp& I, FunctionObj* f, bool check, CudaUnit& out, std::string& why);

std::string cudaPrelude();                             // funkcje pomocnicze dla kerneli operacji na tensorach

// cuda.cpp
FunctionObj* cudaFunction(const Value& v);             // funkcja @cuda / @device albo nullptr
Value cudaMakeBuffer(Interp& I, const std::string& dtype, Args& a);
void installCuda(Interp& I, const EnvRef& builtins);
int gpuDevice(Interp& I, const Value& spec);           // numer karty albo -1 (CPU)
Value gpuBuffer(Interp& I, int dev, GT t, int64_t n, bool zero);
bool isGpuBuffer(const Value& v);
int gpuBufferInfo(Interp& I, const Value& buf, GT& t, int64_t& n, unsigned long long& addr);     // zwraca numer karty
void gpuWrite(Interp& I, const Value& buf, int64_t off, const void* p, size_t n);                // off, n w bajtach; p = nullptr: zera
void gpuRead(Interp& I, const Value& buf, int64_t off, void* p, size_t n);
Value gpuCopyTo(Interp& I, const Value& buf, int dev);
// Uruchamia kernel axk ze źródła src() (key: jego nazwa w pamięci podręcznej); uses: bufory i czy kernel do nich zapisuje.
void gpuRun(Interp& I, int dev, const std::string& name, const std::string& key, const std::function<std::string()>& src, int64_t blocks, int64_t block,
            std::vector<void*> args, std::vector<std::pair<Value, bool>> uses);

// tensor.cpp
void installTensor(Interp& I, const EnvRef& builtins);
Value tensorSpecialize(Interp& I, const Value& fn, const std::string& dtype);       // tensor.rand<f32>
Value tensorBuffer(const Value& v);                    // bufor na karcie albo none (tensor na CPU)
int tensorView(const Value& v, int& dtype, int64_t& off, int64_t dim[4], int64_t stride[4]);     // zwraca liczbę wymiarów
void* tensorHost(const Value& v);                      // dane na CPU (pierwszy element) albo nullptr
bool tensorContiguous(const Value& v, int64_t& n);
std::string tensorTypeName(const Value& v);

} // namespace ax
