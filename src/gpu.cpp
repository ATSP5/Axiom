// Axiom — GPU Runtime (etap 5): tensory, pamięć urządzenia, kernele @cuda, uruchamianie asynchroniczne.
//
// Ścieżka kompilacji kerneli: AST funkcji @cuda -> CUDA C -> NVRTC (PTX) -> CUDA Driver API (cuModuleLoadData,
// cuLaunchKernel). Obie biblioteki (nvcuda / libcuda i nvrtc) są ładowane dynamicznie przy pierwszym użyciu,
// więc interpreter nie zależy od CUDA przy budowaniu ani przy starcie. Bez GPU (albo po cuda.emulate(true),
// AXIOM_GPU=emulate) urządzenie `gpu` jest emulowane na CPU: pamięć urządzenia leży w RAM, a kernele wykonuje
// interpreter — wątek po wątku, a gdy kernel używa gpu.sync_threads(), wątki bloku działają jako lekkie
// zadania planisty z barierą. Dzięki temu ten sam program działa (i jest testowany) z GPU i bez niego.
//
// Tensory: tensor.zeros / ones / empty / full / rand / arange / linspace / from_list, typy f32 f64 i32 i64 bool,
// kształt n-wymiarowy, .to(gpu) / .to(cpu), operatory elementowe (+ - * / z liczbą albo tensorem tego samego
// kształtu), @ (mnożenie macierzy 2D), redukcje sum / mean / average / min / max (na GPU: redukcja drzewiasta
// w pamięci współdzielonej), indeksowanie, reshape, T, to_list, to_matrix.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "native.h"
#include "pool.h"
#include "tools.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <sstream>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ax {

using namespace nat;
namespace fs = std::filesystem;

namespace {

// ======================================================================= typy elementów
enum class DT : uint8_t { F32, F64, I32, I64, Bool };
size_t dsize(DT t) { return t == DT::F32 || t == DT::I32 ? 4 : t == DT::Bool ? 1 : 8; }
const char* dname(DT t) {
    switch (t) { case DT::F32: return "f32"; case DT::F64: return "f64"; case DT::I32: return "i32"; case DT::I64: return "i64"; default: return "bool"; }
}
const char* cname(DT t) {
    switch (t) { case DT::F32: return "float"; case DT::F64: return "double"; case DT::I32: return "int"; case DT::I64: return "long long"; default: return "unsigned char"; }
}
bool isFloatDT(DT t) { return t == DT::F32 || t == DT::F64; }
bool parseDT(std::string s, DT& out) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    if (s == "f32" || s == "float32") out = DT::F32;
    else if (s == "f64" || s == "float" || s == "float64" || s == "double") out = DT::F64;
    else if (s == "i32" || s == "int32") out = DT::I32;
    else if (s == "i64" || s == "int" || s == "int64") out = DT::I64;
    else if (s == "bool") out = DT::Bool;
    else return false;
    return true;
}
DT promote(DT a, DT b) {
    if (a == b) return a;
    if (isFloatDT(a) || isFloatDT(b)) return (a == DT::F64 || b == DT::F64 || a == DT::I64 || b == DT::I64) ? DT::F64 : DT::F32;
    if (a == DT::I64 || b == DT::I64) return DT::I64;
    return DT::I32;
}
double getD(const char* p, DT t, size_t i) {
    switch (t) {
        case DT::F32: { float v; std::memcpy(&v, p + 4 * i, 4); return v; }
        case DT::F64: { double v; std::memcpy(&v, p + 8 * i, 8); return v; }
        case DT::I32: { int32_t v; std::memcpy(&v, p + 4 * i, 4); return v; }
        case DT::I64: { int64_t v; std::memcpy(&v, p + 8 * i, 8); return (double)v; }
        default: return p[i] ? 1.0 : 0.0;
    }
}
int64_t getI(const char* p, DT t, size_t i) {
    if (t == DT::I64) { int64_t v; std::memcpy(&v, p + 8 * i, 8); return v; }
    if (t == DT::I32) { int32_t v; std::memcpy(&v, p + 4 * i, 4); return v; }
    if (t == DT::Bool) return p[i] ? 1 : 0;
    return (int64_t)getD(p, t, i);
}
void setD(char* p, DT t, size_t i, double v) {
    switch (t) {
        case DT::F32: { float f = (float)v; std::memcpy(p + 4 * i, &f, 4); break; }
        case DT::F64: std::memcpy(p + 8 * i, &v, 8); break;
        case DT::I32: { int32_t x = (int32_t)v; std::memcpy(p + 4 * i, &x, 4); break; }
        case DT::I64: { int64_t x = (int64_t)v; std::memcpy(p + 8 * i, &x, 8); break; }
        default: p[i] = v != 0 ? 1 : 0; break;
    }
}
void setI(char* p, DT t, size_t i, int64_t v) {
    if (t == DT::I64) std::memcpy(p + 8 * i, &v, 8);
    else if (t == DT::I32) { int32_t x = (int32_t)v; std::memcpy(p + 4 * i, &x, 4); }
    else if (t == DT::Bool) p[i] = v != 0 ? 1 : 0;
    else setD(p, t, i, (double)v);
}

// ======================================================================= biblioteki CUDA (ładowane dynamicznie)
void* openLib(const std::string& path) {
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w((size_t)std::max(0, n - 1), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
    bool abs = path.find_first_of("\\/") != std::string::npos;
    return (void*)LoadLibraryExW(w.c_str(), nullptr, abs ? LOAD_WITH_ALTERED_SEARCH_PATH : 0);
#else
    return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}
void* sym(void* lib, const char* name) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

using CUres = int;
using CUdptr = unsigned long long;
struct Cuda {
    bool tried = false, ok = false;
    std::string why, name, nvrtcLib, arch;
    int ccMajor = 0, ccMinor = 0, sms = 0, maxThreads = 1024, driverVersion = 0, devCount = 0;
    size_t mem = 0;
    void* ctx = nullptr;
    void* stream = nullptr;
    CUres (*Init)(unsigned) = nullptr;
    CUres (*DriverGetVersion)(int*) = nullptr;
    CUres (*DeviceGetCount)(int*) = nullptr;
    CUres (*DeviceGet)(int*, int) = nullptr;
    CUres (*DeviceGetName)(char*, int, int) = nullptr;
    CUres (*DeviceGetAttribute)(int*, int, int) = nullptr;
    CUres (*DeviceTotalMem)(size_t*, int) = nullptr;
    CUres (*DevicePrimaryCtxRetain)(void**, int) = nullptr;
    CUres (*CtxSetCurrent)(void*) = nullptr;
    CUres (*CtxSynchronize)() = nullptr;
    CUres (*ModuleLoadData)(void**, const void*) = nullptr;
    CUres (*ModuleGetFunction)(void**, void*, const char*) = nullptr;
    CUres (*MemAlloc)(CUdptr*, size_t) = nullptr;
    CUres (*MemFree)(CUdptr) = nullptr;
    CUres (*MemcpyHtoD)(CUdptr, const void*, size_t) = nullptr;
    CUres (*MemcpyDtoH)(void*, CUdptr, size_t) = nullptr;
    CUres (*MemcpyDtoD)(CUdptr, CUdptr, size_t) = nullptr;
    CUres (*MemsetD8)(CUdptr, unsigned char, size_t) = nullptr;
    CUres (*LaunchKernel)(void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void*, void**, void**) = nullptr;
    CUres (*StreamCreate)(void**, unsigned) = nullptr;
    CUres (*StreamQuery)(void*) = nullptr;
    CUres (*StreamSynchronize)(void*) = nullptr;
    CUres (*GetErrorString)(CUres, const char**) = nullptr;
    // NVRTC
    int (*nvrtcCreateProgram)(void**, const char*, const char*, int, const char* const*, const char* const*) = nullptr;
    int (*nvrtcCompileProgram)(void*, int, const char* const*) = nullptr;
    int (*nvrtcGetPTXSize)(void*, size_t*) = nullptr;
    int (*nvrtcGetPTX)(void*, char*) = nullptr;
    int (*nvrtcGetProgramLogSize)(void*, size_t*) = nullptr;
    int (*nvrtcGetProgramLog)(void*, char*) = nullptr;
    int (*nvrtcDestroyProgram)(void**) = nullptr;
    std::map<std::string, void*> functions;   // źródło + nazwa -> CUfunction
};

std::string cuErr(Cuda& C, CUres r) {
    const char* s = nullptr;
    if (C.GetErrorString) C.GetErrorString(r, &s);
    return std::string(s ? s : "błąd CUDA") + " (" + std::to_string(r) + ")";
}

std::vector<std::string> nvrtcCandidates() {
    std::vector<std::string> c;
#ifdef _WIN32
    static const char* names[] = {"nvrtc64_130_0.dll", "nvrtc64_120_0.dll", "nvrtc64_112_0.dll", "nvrtc64_111_0.dll", "nvrtc64_110_0.dll", "nvrtc64_102_0.dll", "nvrtc64_101_0.dll"};
    std::vector<std::string> dirs;
    if (const char* p = std::getenv("AXIOM_NVRTC")) c.push_back(p);
    // CUDA_PATH oraz CUDA_PATH_Vxx_y (instalator CUDA ustawia je dla każdej wersji)
    if (const char* p = std::getenv("CUDA_PATH")) dirs.push_back(p);
    LPWCH env = GetEnvironmentStringsW();
    if (env) {
        for (LPWCH e = env; *e; e += wcslen(e) + 1) {
            std::wstring s(e);
            if (s.rfind(L"CUDA_PATH_V", 0) != 0) continue;
            size_t eq = s.find(L'=');
            if (eq == std::wstring::npos) continue;
            std::wstring v = s.substr(eq + 1);
            int n = WideCharToMultiByte(CP_UTF8, 0, v.c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::string u((size_t)std::max(0, n - 1), '\0');
            if (n > 1) WideCharToMultiByte(CP_UTF8, 0, v.c_str(), -1, &u[0], n, nullptr, nullptr);
            dirs.push_back(u);
        }
        FreeEnvironmentStringsW(env);
    }
    for (auto& d : dirs) for (const char* n : names) { c.push_back(d + "\\bin\\" + n); c.push_back(d + "\\bin\\x64\\" + n); }
    for (const char* n : names) c.push_back(n);
#else
    if (const char* p = std::getenv("AXIOM_NVRTC")) c.push_back(p);
    for (const char* n : {"libnvrtc.so", "libnvrtc.so.13", "libnvrtc.so.12", "libnvrtc.so.11.2", "/usr/local/cuda/lib64/libnvrtc.so"}) c.push_back(n);
#endif
    return c;
}

Cuda& cuda() {
    static Cuda C;
    if (C.tried) return C;
    C.tried = true;
    if (const char* g = std::getenv("AXIOM_GPU")) {
        std::string s = g;
        if (s == "0" || s == "emulate" || s == "cpu") { C.why = "GPU wyłączone (AXIOM_GPU=" + s + ")"; return C; }
    }
#ifdef _WIN32
    void* h = openLib("nvcuda.dll");
#elif defined(__APPLE__)
    void* h = nullptr;
#else
    void* h = openLib("libcuda.so.1");
    if (!h) h = openLib("libcuda.so");
#endif
    if (!h) { C.why = "brak sterownika CUDA (nvcuda / libcuda)"; return C; }
    bool miss = false;
    std::string missing;
    auto get = [&](auto& fp, const char* n) {
        fp = reinterpret_cast<std::remove_reference_t<decltype(fp)>>(sym(h, n));
        if (!fp) { miss = true; if (missing.empty()) missing = n; }
    };
    get(C.Init, "cuInit");
    get(C.DriverGetVersion, "cuDriverGetVersion");
    get(C.DeviceGetCount, "cuDeviceGetCount");
    get(C.DeviceGet, "cuDeviceGet");
    get(C.DeviceGetName, "cuDeviceGetName");
    get(C.DeviceGetAttribute, "cuDeviceGetAttribute");
    get(C.DeviceTotalMem, "cuDeviceTotalMem_v2");
    get(C.DevicePrimaryCtxRetain, "cuDevicePrimaryCtxRetain");
    get(C.CtxSetCurrent, "cuCtxSetCurrent");
    get(C.CtxSynchronize, "cuCtxSynchronize");
    get(C.ModuleLoadData, "cuModuleLoadData");
    get(C.ModuleGetFunction, "cuModuleGetFunction");
    get(C.MemAlloc, "cuMemAlloc_v2");
    get(C.MemFree, "cuMemFree_v2");
    get(C.MemcpyHtoD, "cuMemcpyHtoD_v2");
    get(C.MemcpyDtoH, "cuMemcpyDtoH_v2");
    get(C.MemcpyDtoD, "cuMemcpyDtoD_v2");
    get(C.MemsetD8, "cuMemsetD8_v2");
    get(C.LaunchKernel, "cuLaunchKernel");
    get(C.StreamCreate, "cuStreamCreate");
    get(C.StreamQuery, "cuStreamQuery");
    get(C.StreamSynchronize, "cuStreamSynchronize");
    get(C.GetErrorString, "cuGetErrorString");
    if (miss) { C.why = "sterownik CUDA bez funkcji " + missing; return C; }
    if (CUres r = C.Init(0)) { C.why = "cuInit: " + cuErr(C, r); return C; }
    C.DriverGetVersion(&C.driverVersion);
    if (C.DeviceGetCount(&C.devCount) || C.devCount == 0) { C.why = "brak urządzeń CUDA"; return C; }
    int dev = 0;
    C.DeviceGet(&dev, 0);
    char nm[256] = {0};
    C.DeviceGetName(nm, 255, dev);
    C.name = nm;
    C.DeviceGetAttribute(&C.ccMajor, 75, dev);
    C.DeviceGetAttribute(&C.ccMinor, 76, dev);
    C.DeviceGetAttribute(&C.sms, 16, dev);
    C.DeviceGetAttribute(&C.maxThreads, 1, dev);
    C.DeviceTotalMem(&C.mem, dev);
    if (CUres r = C.DevicePrimaryCtxRetain(&C.ctx, dev)) { C.why = "kontekst CUDA: " + cuErr(C, r); return C; }
    C.CtxSetCurrent(C.ctx);
    if (CUres r = C.StreamCreate(&C.stream, 0)) { C.why = "strumień CUDA: " + cuErr(C, r); return C; }
    // NVRTC: pierwsza wersja, która umie wygenerować kod dla architektury urządzenia
    int cc = C.ccMajor * 10 + C.ccMinor;
    std::string tried;
    for (auto& cand : nvrtcCandidates()) {
        void* nh = openLib(cand);
        if (!nh) continue;
        int (*numArchs)(int*) = reinterpret_cast<int (*)(int*)>(sym(nh, "nvrtcGetNumSupportedArchs"));
        int (*archs)(int*) = reinterpret_cast<int (*)(int*)>(sym(nh, "nvrtcGetSupportedArchs"));
        int best = 0;
        if (numArchs && archs) {
            int n = 0;
            numArchs(&n);
            std::vector<int> a((size_t)std::max(n, 0));
            if (n > 0) archs(a.data());
            for (int x : a) if (x <= cc && x > best) best = x;
        } else best = cc;   // starsze NVRTC: zakładamy zgodność
        if (!best) { tried += (tried.empty() ? "" : ", ") + cand; continue; }
        auto g2 = [&](auto& fp, const char* n) { fp = reinterpret_cast<std::remove_reference_t<decltype(fp)>>(sym(nh, n)); return fp != nullptr; };
        if (!g2(C.nvrtcCreateProgram, "nvrtcCreateProgram") || !g2(C.nvrtcCompileProgram, "nvrtcCompileProgram") ||
            !g2(C.nvrtcGetPTXSize, "nvrtcGetPTXSize") || !g2(C.nvrtcGetPTX, "nvrtcGetPTX") || !g2(C.nvrtcGetProgramLogSize, "nvrtcGetProgramLogSize") ||
            !g2(C.nvrtcGetProgramLog, "nvrtcGetProgramLog") || !g2(C.nvrtcDestroyProgram, "nvrtcDestroyProgram"))
            continue;
        C.nvrtcLib = cand;
        C.arch = "compute_" + std::to_string(best);
        break;
    }
    if (C.nvrtcLib.empty()) {
        C.why = tried.empty() ? "nie znaleziono NVRTC (CUDA Toolkit)" : "NVRTC nie obsługuje architektury sm_" + std::to_string(cc) + " (" + tried + ")";
        return C;
    }
    C.ok = true;
    return C;
}

bool g_emulate = false;        // cuda.emulate(true) / AXIOM_GPU=emulate / brak GPU
bool g_warned = false;
bool realGpu() { return !g_emulate && cuda().ok; }
void checkGpu(Interp& I) {
    if (realGpu() || g_emulate) return;
    if (!g_warned) {
        g_warned = true;
        std::fflush(stdout);
        std::fprintf(stderr, "%s%s%s\n", L("axiom: GPU niedostępne (", "axiom: GPU unavailable ("), cuda().why.c_str(),
                     L(") — urządzenie gpu jest emulowane na CPU", ") — the gpu device is emulated on the CPU"));
    }
    g_emulate = true;
    (void)I;
}

void cuCheck(Interp& I, CUres r, const char* what) {
    if (r) I.raise("RuntimeError", std::string("CUDA ") + what + ": " + cuErr(cuda(), r));
}

// kompilacja źródła CUDA C (NVRTC) i pobranie funkcji (z pamięcią podręczną)
void* cuFunction(Interp& I, const std::string& src, const std::string& fname) {
    Cuda& C = cuda();
    std::string key = fname + "\n" + src;
    auto it = C.functions.find(key);
    if (it != C.functions.end()) return it->second;
    void* prog = nullptr;
    if (C.nvrtcCreateProgram(&prog, src.c_str(), "axiom.cu", 0, nullptr, nullptr)) I.raise("RuntimeError", "NVRTC: nie można utworzyć programu");
    std::string archOpt = "--gpu-architecture=" + C.arch;
    const char* opts[] = {archOpt.c_str(), "--std=c++14"};
    int rc = C.nvrtcCompileProgram(prog, 2, opts);
    if (rc) {
        size_t n = 0;
        C.nvrtcGetProgramLogSize(prog, &n);
        std::string log(n, '\0');
        if (n) C.nvrtcGetProgramLog(prog, &log[0]);
        C.nvrtcDestroyProgram(&prog);
        while (!log.empty() && (log.back() == '\0' || log.back() == '\n')) log.pop_back();
        if (std::getenv("AXIOM_GPU_KEEP")) log += "\n--- źródło ---\n" + src;
        I.raise("RuntimeError", "błąd kompilacji kernela (NVRTC): " + log);
    }
    size_t n = 0;
    C.nvrtcGetPTXSize(prog, &n);
    std::string ptx(n, '\0');
    C.nvrtcGetPTX(prog, &ptx[0]);
    C.nvrtcDestroyProgram(&prog);
    C.CtxSetCurrent(C.ctx);
    void* mod = nullptr;
    cuCheck(I, C.ModuleLoadData(&mod, ptx.c_str()), "cuModuleLoadData");
    void* fn = nullptr;
    cuCheck(I, C.ModuleGetFunction(&fn, mod, fname.c_str()), "cuModuleGetFunction");
    C.functions[key] = fn;
    return fn;
}

// ======================================================================= pamięć urządzenia i tensory
// Bufor urządzenia: na prawdziwym GPU wskaźnik CUdeviceptr; w emulacji dane w `data` (RAM).
struct DevBuf : BytesObj {
    CUdptr ptr = 0;
    size_t bytes = 0;
    DevBuf() : BytesObj("") {}
    ~DevBuf() override { if (ptr && cuda().ok) cuda().MemFree(ptr); }
};

ClassObj* g_tensorCls = nullptr;
ClassObj* g_kernelCls = nullptr;
ClassObj* g_streamCls = nullptr;
Value g_gpuModule;
std::mt19937_64 g_rng(42);

struct TV {
    DT dt = DT::F64;
    std::vector<int64_t> shape;
    size_t n = 0;
    bool gpu = false;
    BytesObj* host = nullptr;   // cpu
    DevBuf* dev = nullptr;      // gpu (prawdziwe albo emulowane)
};

bool isTensor(const Value& v) { return g_tensorCls && isKind(v, Kind::Instance) && as<InstanceObj>(v)->cls == g_tensorCls; }

TV tv(Interp& I, const Value& v) {
    if (!isTensor(v)) I.raise("TypeError", "oczekiwano tensora, otrzymano '" + I.typeName(v) + "'");
    TV t;
    auto* inst = as<InstanceObj>(v);
    parseDT(as<StrObj>(*inst->field(intern("dtype")))->s, t.dt);
    for (auto& x : as<TupleObj>(*inst->field(intern("shape")))->items) t.shape.push_back(x.i);
    t.n = 1;
    for (auto s : t.shape) t.n *= (size_t)s;
    t.gpu = as<StrObj>(*inst->field(intern("device")))->s == "gpu";
    Value* b = inst->field(intern("__buf__"));
    if (t.gpu) t.dev = static_cast<DevBuf*>(as<BytesObj>(*b));
    else t.host = as<BytesObj>(*b);
    return t;
}

Value shapeTuple(const std::vector<int64_t>& s) {
    std::vector<Value> v;
    for (auto x : s) v.push_back(Value::integer(x));
    return mkTuple(v);
}

// nowy tensor; dane: host (cpu) albo bufor urządzenia (gpu); zera
Value newTensor(Interp& I, DT dt, const std::vector<int64_t>& shape, bool gpu) {
    size_t n = 1;
    for (auto s : shape) { if (s < 0) I.raise("ValueError", "wymiary tensora nie mogą być ujemne"); n *= (size_t)s; }
    if ((double)n * (double)dsize(dt) > 8e9) I.raise("MemoryError", "tensor jest za duży");
    Value v = newInst(I, g_tensorCls);
    F(v, "dtype") = mkStr(dname(dt));
    F(v, "shape") = shapeTuple(shape);
    F(v, "device") = mkStr(gpu ? "gpu" : "cpu");
    size_t bytes = n * dsize(dt);
    if (!gpu) {
        F(v, "__buf__") = mkBytes(std::string(bytes, '\0'));
        return v;
    }
    checkGpu(I);
    auto d = std::make_shared<DevBuf>();
    d->bytes = bytes;
    if (realGpu()) {
        Cuda& C = cuda();
        C.CtxSetCurrent(C.ctx);
        if (bytes) {
            cuCheck(I, C.MemAlloc(&d->ptr, bytes), "cuMemAlloc");
            cuCheck(I, C.MemsetD8(d->ptr, 0, bytes), "cuMemset");
        }
    } else d->data.assign(bytes, '\0');
    F(v, "__buf__") = Value::obj(d);
    return v;
}

void gpuSync(Interp& I) {
    if (realGpu()) cuCheck(I, cuda().StreamSynchronize(cuda().stream), "synchronizacja");
}

// dane tensora w RAM (kopia z urządzenia, jeśli trzeba)
std::string hostData(Interp& I, const TV& t) {
    if (!t.gpu) return t.host->data;
    if (!t.dev->ptr) return t.dev->data;
    gpuSync(I);
    std::string out(t.dev->bytes, '\0');
    if (t.dev->bytes) cuCheck(I, cuda().MemcpyDtoH(&out[0], t.dev->ptr, t.dev->bytes), "kopiowanie GPU -> CPU");
    return out;
}
// wskaźnik do danych w RAM, które można modyfikować (cpu albo emulowane gpu); nullptr dla prawdziwego GPU
char* hostPtr(const TV& t) {
    if (!t.gpu) return t.host->data.empty() ? nullptr : &t.host->data[0];
    if (t.dev->ptr) return nullptr;
    return t.dev->data.empty() ? nullptr : &t.dev->data[0];
}
void storeData(Interp& I, const TV& t, const std::string& data) {
    if (!t.gpu) { t.host->data = data; return; }
    if (!t.dev->ptr) { t.dev->data = data; return; }
    gpuSync(I);
    if (!data.empty()) cuCheck(I, cuda().MemcpyHtoD(t.dev->ptr, data.data(), data.size()), "kopiowanie CPU -> GPU");
}

bool isDeviceGpu(Interp& I, const Value& d) {
    if (d.isNone()) return false;
    if (isKind(d, Kind::Module) && d.o == g_gpuModule.o) return true;
    if (isKind(d, Kind::Str)) {
        std::string s = as<StrObj>(d)->s;
        if (s == "gpu" || s == "cuda") return true;
        if (s == "cpu") return false;
        I.raise("ValueError", "nieznane urządzenie '" + s + "' (cpu albo gpu)");
    }
    I.raise("TypeError", "urządzenie musi być cpu albo gpu");
}

// ---- tworzenie tensorów
std::vector<int64_t> shapeArgs(Interp& I, const Args& a, size_t from, const char* fn) {
    std::vector<int64_t> s;
    if (a.pos.size() == from + 1 && (isKind(a.pos[from], Kind::Tuple) || isKind(a.pos[from], Kind::List))) {
        auto& items = isKind(a.pos[from], Kind::Tuple) ? as<TupleObj>(a.pos[from])->items : as<ListObj>(a.pos[from])->items;
        for (auto& x : items) { if (!x.isInt()) I.raise("TypeError", std::string(fn) + "(): wymiary muszą być liczbami całkowitymi"); s.push_back(x.i); }
        return s;
    }
    for (size_t i = from; i < a.pos.size(); i++) {
        if (!a.pos[i].isInt()) I.raise("TypeError", std::string(fn) + "(): wymiary muszą być liczbami całkowitymi");
        s.push_back(a.pos[i].i);
    }
    return s;
}
// typ elementów: z <T> (dane wbudowanej funkcji), argumentu dtype = ... albo domyślny
DT dtypeOf(Interp& I, const Value& self, const Args& a, DT def) {
    DT d = def;
    if (isKind(self, Kind::Str) && !as<StrObj>(self)->s.empty() && !parseDT(as<StrObj>(self)->s, d))
        I.raise("TypeError", "nieobsługiwany typ elementów tensora '" + as<StrObj>(self)->s + "' (f32, f64, i32, i64, bool)");
    if (const Value* v = a.getKw(intern("dtype"))) {
        std::string s = isKind(*v, Kind::Str) ? as<StrObj>(*v)->s : I.str(*v);
        if (isKind(*v, Kind::Class)) s = as<ClassObj>(*v)->name;
        if (!parseDT(s, d)) I.raise("TypeError", "nieobsługiwany typ elementów tensora '" + s + "' (f32, f64, i32, i64, bool)");
    }
    return d;
}
bool deviceKw(Interp& I, const Args& a) {
    const Value* d = a.getKw(intern("device"));
    return d && isDeviceGpu(I, *d);
}

Value filled(Interp& I, Value self, Args& a, double fill, const char* fn) {
    auto shape = shapeArgs(I, a, 0, fn);
    if (shape.empty()) I.raise("TypeError", std::string(fn) + "(): podaj wymiary, np. tensor." + fn + "<f32>(1024)");
    DT dt = dtypeOf(I, self, a, DT::F32);
    bool gpu = deviceKw(I, a);
    Value t = newTensor(I, dt, shape, false);
    if (fill != 0) {
        TV x = tv(I, t);
        for (size_t i = 0; i < x.n; i++) setD(&x.host->data[0], dt, i, fill);
    }
    if (!gpu) return t;
    Value g = newTensor(I, dt, shape, true);
    storeData(I, tv(I, g), tv(I, t).host->data);
    return g;
}
Value tZeros(Interp& I, Value self, Args& a) { return filled(I, self, a, 0, "zeros"); }
Value tOnes(Interp& I, Value self, Args& a) { return filled(I, self, a, 1, "ones"); }
Value tEmpty(Interp& I, Value self, Args& a) { return filled(I, self, a, 0, "empty"); }
Value tFull(Interp& I, Value self, Args& a) {
    if (a.pos.size() < 2 || !a.pos.back().isNum()) I.raise("TypeError", "full(wymiary..., wartość)");
    Args b = a;
    double v = b.pos.back().num();
    b.pos.pop_back();
    if (v == 0) return filled(I, self, b, 0, "full");
    return filled(I, self, b, v, "full");
}
Value tRand(Interp& I, Value self, Args& a) {
    auto shape = shapeArgs(I, a, 0, "rand");
    DT dt = dtypeOf(I, self, a, DT::F32);
    Value t = newTensor(I, dt, shape, false);
    TV x = tv(I, t);
    std::uniform_real_distribution<double> u(0.0, 1.0);
    for (size_t i = 0; i < x.n; i++) setD(&x.host->data[0], dt, i, isFloatDT(dt) ? u(g_rng) : (double)(g_rng() % 2));
    if (!deviceKw(I, a)) return t;
    Value g = newTensor(I, dt, shape, true);
    storeData(I, tv(I, g), x.host->data);
    return g;
}
Value tSeed(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "seed"); g_rng.seed((uint64_t)argInt(I, a, 0, "seed")); return Value(); }

void flatten(Interp& I, const Value& v, std::vector<int64_t>& shape, size_t depth, std::vector<Value>& out) {
    bool seq = isKind(v, Kind::List) || isKind(v, Kind::Tuple);
    if (!seq) {
        if (depth != shape.size()) I.raise("ValueError", "from_list(): nieregularny kształt listy");
        out.push_back(v);
        return;
    }
    auto& items = isKind(v, Kind::List) ? as<ListObj>(v)->items : as<TupleObj>(v)->items;
    if (depth == shape.size()) {
        if (!out.empty()) I.raise("ValueError", "from_list(): nieregularny kształt listy");
        shape.push_back((int64_t)items.size());
    } else if (shape[depth] != (int64_t)items.size()) I.raise("ValueError", "from_list(): nieregularny kształt listy");
    for (auto& x : items) flatten(I, x, shape, depth + 1, out);
}
Value fromValue(Interp& I, const Value& src, DT* forced, bool gpu) {
    std::vector<int64_t> shape;
    std::vector<Value> flat;
    if (isKind(src, Kind::Matrix)) {
        auto* m = as<MatrixObj>(src);
        if (!m->im.empty()) I.raise("TypeError", "tensor z macierzy zespolonej");
        shape = {m->r, m->c};
        DT dt = forced ? *forced : DT::F64;
        Value t = newTensor(I, dt, shape, false);
        TV x = tv(I, t);
        for (size_t i = 0; i < x.n; i++) setD(&x.host->data[0], dt, i, m->d[i]);
        if (!gpu) return t;
        Value g = newTensor(I, dt, shape, true);
        storeData(I, tv(I, g), x.host->data);
        return g;
    }
    if (isTensor(src)) {
        TV s = tv(I, src);
        DT dt = forced ? *forced : s.dt;
        std::string data = hostData(I, s);
        Value t = newTensor(I, dt, s.shape, false);
        TV x = tv(I, t);
        for (size_t i = 0; i < x.n; i++) {
            if (isFloatDT(dt)) setD(&x.host->data[0], dt, i, getD(data.data(), s.dt, i));
            else setI(&x.host->data[0], dt, i, getI(data.data(), s.dt, i));
        }
        if (!gpu) return t;
        Value g = newTensor(I, dt, s.shape, true);
        storeData(I, tv(I, g), x.host->data);
        return g;
    }
    flatten(I, src, shape, 0, flat);
    DT dt = DT::I64;
    bool anyFloat = false, allBool = !flat.empty();
    for (auto& v : flat) {
        if (v.isFloat()) anyFloat = true;
        else if (!v.isInt() && !v.isBool()) I.raise("TypeError", "from_list(): elementy tensora muszą być liczbami");
        if (!v.isBool()) allBool = false;
    }
    dt = forced ? *forced : anyFloat ? DT::F64 : allBool ? DT::Bool : DT::I64;
    Value t = newTensor(I, dt, shape, false);
    TV x = tv(I, t);
    for (size_t i = 0; i < flat.size(); i++) {
        if (flat[i].isFloat()) setD(&x.host->data[0], dt, i, flat[i].f);
        else setI(&x.host->data[0], dt, i, flat[i].isBool() ? (int64_t)flat[i].b : flat[i].i);
    }
    if (!gpu) return t;
    Value g = newTensor(I, dt, shape, true);
    storeData(I, tv(I, g), x.host->data);
    return g;
}
Value tFromList(Interp& I, Value self, Args& a) {
    if (a.pos.size() != 1) I.raise("TypeError", "from_list(lista, dtype = ...)");
    bool hasType = (isKind(self, Kind::Str) && !as<StrObj>(self)->s.empty()) || a.getKw(intern("dtype"));
    DT dt = dtypeOf(I, self, a, DT::F64);
    return fromValue(I, a.pos[0], hasType ? &dt : nullptr, deviceKw(I, a));
}
Value tArange(Interp& I, Value self, Args& a) {
    if (a.pos.empty() || a.pos.size() > 3) I.raise("TypeError", "arange(koniec) / arange(start, koniec, krok)");
    for (auto& v : a.pos) if (!v.isNum()) I.raise("TypeError", "arange(): argumenty muszą być liczbami");
    double lo = a.pos.size() == 1 ? 0 : a.pos[0].num(), hi = a.pos.size() == 1 ? a.pos[0].num() : a.pos[1].num();
    double st = a.pos.size() == 3 ? a.pos[2].num() : 1;
    if (st == 0) I.raise("ValueError", "arange(): krok nie może być zerem");
    bool allInt = true;
    for (auto& v : a.pos) allInt = allInt && v.isInt();
    DT dt = dtypeOf(I, self, a, allInt ? DT::I64 : DT::F64);
    int64_t n = (int64_t)std::max(0.0, std::ceil((hi - lo) / st));
    Value t = newTensor(I, dt, {n}, false);
    TV x = tv(I, t);
    for (int64_t i = 0; i < n; i++) setD(&x.host->data[0], dt, (size_t)i, lo + (double)i * st);
    if (!deviceKw(I, a)) return t;
    Value g = newTensor(I, dt, {n}, true);
    storeData(I, tv(I, g), x.host->data);
    return g;
}
Value tLinspace(Interp& I, Value self, Args& a) {
    if (a.pos.size() != 3 || !a.pos[0].isNum() || !a.pos[1].isNum() || !a.pos[2].isInt()) I.raise("TypeError", "linspace(start, koniec, n)");
    DT dt = dtypeOf(I, self, a, DT::F64);
    int64_t n = a.pos[2].i;
    Value t = newTensor(I, dt, {n}, false);
    TV x = tv(I, t);
    double lo = a.pos[0].num(), hi = a.pos[1].num();
    for (int64_t i = 0; i < n; i++) setD(&x.host->data[0], dt, (size_t)i, n == 1 ? lo : lo + (hi - lo) * (double)i / (double)(n - 1));
    if (!deviceKw(I, a)) return t;
    Value g = newTensor(I, dt, {n}, true);
    storeData(I, tv(I, g), x.host->data);
    return g;
}

// ---- metody tensora
Value elemValue(DT dt, const char* p, size_t i) {
    if (dt == DT::Bool) return Value::boolean(p[i] != 0);
    if (isFloatDT(dt)) return Value::flt(getD(p, dt, i));
    return Value::integer(getI(p, dt, i));
}
Value nested(const std::string& data, DT dt, const std::vector<int64_t>& shape, size_t dim, size_t& pos) {
    if (dim == shape.size()) return elemValue(dt, data.data(), pos++);
    auto l = mkList();
    for (int64_t i = 0; i < shape[dim]; i++) as<ListObj>(l)->items.push_back(nested(data, dt, shape, dim + 1, pos));
    return l;
}
Value mTo(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "to");
    TV t = tv(I, self);
    bool gpu = isDeviceGpu(I, a.pos[0]);
    if (gpu == t.gpu) return self;
    std::string data = hostData(I, t);
    Value r = newTensor(I, t.dt, t.shape, gpu);
    storeData(I, tv(I, r), data);
    return r;
}
Value mCpu(Interp& I, Value self, Args& a) { Args b; b.pos.push_back(mkStr("cpu")); (void)a; return mTo(I, self, b); }
Value mGpu(Interp& I, Value self, Args& a) { Args b; b.pos.push_back(mkStr("gpu")); (void)a; return mTo(I, self, b); }
Value mToList(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "to_list");
    TV t = tv(I, self);
    std::string data = hostData(I, t);
    size_t pos = 0;
    if (t.shape.empty()) return elemValue(t.dt, data.data(), 0);
    return nested(data, t.dt, t.shape, 0, pos);
}
Value mItem(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "item");
    TV t = tv(I, self);
    if (t.n != 1) I.raise("ValueError", "item(): tensor ma " + std::to_string(t.n) + " elementów");
    return elemValue(t.dt, hostData(I, t).data(), 0);
}
Value mToMatrix(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "to_matrix");
    TV t = tv(I, self);
    if (t.shape.size() > 2) I.raise("ValueError", "to_matrix(): tensor ma więcej niż 2 wymiary");
    int64_t r = t.shape.size() == 2 ? t.shape[0] : 1, c = t.shape.empty() ? 1 : t.shape.back();
    std::string data = hostData(I, t);
    Value m = mkMatrix(r, c, 0);
    for (size_t i = 0; i < t.n; i++) as<MatrixObj>(m)->d[i] = getD(data.data(), t.dt, i);
    return m;
}
Value mAsType(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "astype");
    DT dt;
    std::string s = isKind(a.pos[0], Kind::Class) ? as<ClassObj>(a.pos[0])->name : I.str(a.pos[0]);
    if (!parseDT(s, dt)) I.raise("TypeError", "astype(): nieobsługiwany typ '" + s + "'");
    TV t = tv(I, self);
    return fromValue(I, self, &dt, t.gpu);
}
Value mReshape(Interp& I, Value self, Args& a) {
    TV t = tv(I, self);
    auto shape = shapeArgs(I, a, 0, "reshape");
    int64_t known = 1, infer = -1;
    for (size_t i = 0; i < shape.size(); i++) {
        if (shape[i] == -1) { if (infer >= 0) I.raise("ValueError", "reshape(): tylko jeden wymiar może być -1"); infer = (int64_t)i; }
        else known *= shape[i];
    }
    if (infer >= 0 && known > 0) shape[(size_t)infer] = (int64_t)t.n / known;
    size_t n = 1;
    for (auto s : shape) n *= (size_t)s;
    if (n != t.n) I.raise("ValueError", "reshape(): nie można zmienić kształtu " + std::to_string(t.n) + " elementów");
    Value r = newInst(I, g_tensorCls);
    auto* src = as<InstanceObj>(self);
    for (auto& f : src->fields) as<InstanceObj>(r)->setField(f.first, f.second);   // wspólne dane (widok)
    F(r, "shape") = shapeTuple(shape);
    return r;
}
Value mTranspose(Interp& I, const Value& self) {
    TV t = tv(I, self);
    if (t.shape.size() == 1) return self;
    if (t.shape.size() != 2) I.raise("ValueError", "T: tylko dla tensorów 1D i 2D");
    std::string d = hostData(I, t);
    std::string o(d.size(), '\0');
    size_t es = dsize(t.dt);
    int64_t r = t.shape[0], c = t.shape[1];
    for (int64_t i = 0; i < r; i++)
        for (int64_t j = 0; j < c; j++) std::memcpy(&o[(size_t)(j * r + i) * es], &d[(size_t)(i * c + j) * es], es);
    Value res = newTensor(I, t.dt, {c, r}, t.gpu);
    storeData(I, tv(I, res), o);
    return res;
}
Value mRelease(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "release");
    TV t = tv(I, self);
    if (t.gpu && t.dev->ptr) { gpuSync(I); cuda().MemFree(t.dev->ptr); t.dev->ptr = 0; t.dev->data.assign(t.dev->bytes, '\0'); }
    return Value();
}

// indeks płaski z (i, j, ...) z indeksami ujemnymi
size_t flatIndex(Interp& I, const TV& t, const Value& key) {
    std::vector<int64_t> idx;
    if (key.isInt()) idx.push_back(key.i);
    else if (isKind(key, Kind::Tuple)) {
        for (auto& x : as<TupleObj>(key)->items) { if (!x.isInt()) I.raise("TypeError", "indeks tensora musi być liczbą całkowitą (wycinki: to_list / reshape)"); idx.push_back(x.i); }
    } else I.raise("TypeError", "indeks tensora musi być liczbą całkowitą albo krotką liczb");
    if (idx.size() == 1 && t.shape.size() > 1) {   // A[i] na tensorze wielowymiarowym: indeks płaski
        int64_t i = idx[0];
        if (i < 0) i += (int64_t)t.n;
        if (i < 0 || i >= (int64_t)t.n) I.raise("IndexError", "indeks tensora poza zakresem");
        return (size_t)i;
    }
    if (idx.size() != t.shape.size()) I.raise("IndexError", "tensor ma " + std::to_string(t.shape.size()) + " wymiar(y), podano " + std::to_string(idx.size()) + " indeks(y)");
    size_t flat = 0;
    for (size_t d = 0; d < idx.size(); d++) {
        int64_t i = idx[d];
        if (i < 0) i += t.shape[d];
        if (i < 0 || i >= t.shape[d]) I.raise("IndexError", "indeks tensora poza zakresem");
        flat = flat * (size_t)t.shape[d] + (size_t)i;
    }
    return flat;
}
Value mGetItem(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "__getitem__");
    TV t = tv(I, self);
    size_t i = flatIndex(I, t, a.pos[0]);
    if (char* p = hostPtr(t)) return elemValue(t.dt, p, i);
    gpuSync(I);
    char buf[8];
    cuCheck(I, cuda().MemcpyDtoH(buf, t.dev->ptr + i * dsize(t.dt), dsize(t.dt)), "odczyt elementu");
    return elemValue(t.dt, buf, 0);
}
void writeElem(char* p, DT dt, size_t i, const Value& v) {
    if (v.isFloat()) setD(p, dt, i, v.f);
    else setI(p, dt, i, v.isBool() ? (int64_t)v.b : v.i);
}
Value mSetItem(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "__setitem__");
    TV t = tv(I, self);
    size_t i = flatIndex(I, t, a.pos[0]);
    const Value& v = a.pos[1];
    if (!v.isNum() && !v.isBool()) I.raise("TypeError", "element tensora musi być liczbą");
    if (char* p = hostPtr(t)) { writeElem(p, t.dt, i, v); return Value(); }
    gpuSync(I);
    char buf[8];
    writeElem(buf, t.dt, 0, v);
    cuCheck(I, cuda().MemcpyHtoD(t.dev->ptr + i * dsize(t.dt), buf, dsize(t.dt)), "zapis elementu");
    return Value();
}
Value mLen(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "__len__");
    TV t = tv(I, self);
    return Value::integer(t.shape.empty() ? 1 : t.shape[0]);
}
Value mIter(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "__iter__");
    TV t = tv(I, self);
    std::string d = hostData(I, t);
    auto l = mkList();
    if (t.shape.size() <= 1) for (size_t i = 0; i < t.n; i++) as<ListObj>(l)->items.push_back(elemValue(t.dt, d.data(), i));
    else {
        size_t pos = 0;
        l = nested(d, t.dt, t.shape, 0, pos);
    }
    Args b;
    return I.call(I.builtins->find(intern("iter"))->v, (b.pos.push_back(l), b));
}
std::string fmtElem(DT dt, const char* p, size_t i) {
    if (dt == DT::Bool) return p[i] ? "true" : "false";
    if (isFloatDT(dt)) return fmtFloat(getD(p, dt, i));
    return std::to_string(getI(p, dt, i));
}
Value mRepr(Interp& I, Value self, Args& a) {
    (void)a;
    TV t = tv(I, self);
    std::string d = hostData(I, t);
    std::string s = "tensor<" + std::string(dname(t.dt));
    for (auto x : t.shape) s += ", " + std::to_string(x);
    s += ">";
    if (t.gpu) s += std::string("(gpu") + (realGpu() || (t.dev && t.dev->ptr) ? "" : ", emulacja") + ")";
    s += "[";
    size_t lim = std::min<size_t>(t.n, 12);
    for (size_t i = 0; i < lim; i++) s += (i ? ", " : "") + fmtElem(t.dt, d.data(), i);
    if (lim < t.n) s += ", ...";
    return mkStr(s + "]");
}
Value mNdim(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "ndim"); return Value::integer((int64_t)tv(I, self).shape.size()); }
Value mSize(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "numel"); return Value::integer((int64_t)tv(I, self).n); }

// ======================================================================= kernele generowane (operacje elementowe, redukcje, matmul)
const char* kPrelude = R"CU(
#define AX_I (blockIdx.x * (long long)blockDim.x + threadIdx.x)
template <class A, class B> __device__ auto ax_min(A a, B b) -> decltype(a + b) { return a < b ? a : b; }
template <class A, class B> __device__ auto ax_max(A a, B b) -> decltype(a + b) { return a > b ? a : b; }
template <class T> __device__ T ax_abs(T a) { return a < 0 ? -a : a; }
__device__ inline double ax_div(long long a, long long b) { return (double)a / (double)b; }
__device__ inline double ax_div(int a, int b) { return (double)a / (double)b; }
__device__ inline double ax_div(long long a, int b) { return (double)a / (double)b; }
__device__ inline double ax_div(int a, long long b) { return (double)a / (double)b; }
template <class A, class B> __device__ auto ax_div(A a, B b) -> decltype(a / b) { return a / b; }
template <class A, class B> __device__ auto ax_floordiv(A a, B b) -> decltype(a / b) {
    if ((A)0.5 == 0 && (B)0.5 == 0) { auto q = a / b; if ((a % b != 0) && ((a < 0) != (b < 0))) q--; return q; }
    return floor((double)a / (double)b);
}
__device__ inline long long ax_mod(long long a, long long b) { long long m = a % b; if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
__device__ inline int ax_mod(int a, int b) { int m = a % b; if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
__device__ inline double ax_mod(double a, double b) { double m = fmod(a, b); if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
__device__ inline float ax_mod(float a, float b) { float m = fmodf(a, b); if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
__device__ inline long long ax_ipow(long long b, long long e) { long long r = 1; while (e > 0) { if (e & 1) r *= b; e >>= 1; b *= b; } return r; }
)CU";

unsigned blocksFor(size_t n, unsigned bs) { size_t g = (n + bs - 1) / bs; return (unsigned)std::max<size_t>(1, std::min<size_t>(g, 65535u * 32u)); }

void launch1D(Interp& I, void* fn, size_t n, std::vector<void*>& params) {
    Cuda& C = cuda();
    C.CtxSetCurrent(C.ctx);
    unsigned bs = 256;
    unsigned g = blocksFor(n, bs);
    cuCheck(I, C.LaunchKernel(fn, g, 1, 1, bs, 1, 1, 0, C.stream, params.data(), nullptr), "cuLaunchKernel");
}

// operacje elementowe: '+' '-' '*' '/' (b: tensor albo liczba)
Value elementwise(Interp& I, char op, const Value& av, const Value& bv, bool reflected) {
    TV a = tv(I, av);
    bool scalar = !isTensor(bv);
    if (scalar && !bv.isNum() && !bv.isBool()) I.raise("TypeError", std::string("operator '") + op + "': tensor i '" + I.typeName(bv) + "'");
    TV b;
    if (!scalar) {
        b = tv(I, bv);
        if (b.shape != a.shape) {
            std::string sa, sb;
            for (auto x : a.shape) sa += (sa.empty() ? "" : "x") + std::to_string(x);
            for (auto x : b.shape) sb += (sb.empty() ? "" : "x") + std::to_string(x);
            I.raise("ValueError", "tensory o różnych kształtach (" + sa + " i " + sb + ")");
        }
        if (a.gpu != b.gpu) I.raise("ValueError", "tensory na różnych urządzeniach (użyj .to(gpu) / .to(cpu))");
    }
    DT bt = scalar ? (bv.isFloat() ? (isFloatDT(a.dt) ? a.dt : DT::F64) : a.dt) : b.dt;
    DT rt = promote(a.dt, bt);
    if (op == '/' && !isFloatDT(rt)) rt = DT::F64;
    if (rt == DT::Bool) rt = DT::I64;
    Value res = newTensor(I, rt, a.shape, a.gpu);
    TV r = tv(I, res);
    double sv = scalar ? (bv.isBool() ? (double)bv.b : bv.num()) : 0;
    if (a.gpu && r.dev->ptr) {
        std::string src = kPrelude;
        std::string ta = cname(a.dt), tb = scalar ? (isFloatDT(rt) ? "double" : "long long") : cname(b.dt), tr = cname(rt);
        std::string x = "(" + tr + ")a[i]", y = scalar ? "(" + tr + ")b" : "(" + tr + ")b[i]";
        if (reflected) std::swap(x, y);
        std::string expr = op == '/' ? x + " / " + y : x + " " + op + " " + y;
        src += "extern \"C\" __global__ void axe(const " + ta + "* a, " + (scalar ? tb + " b" : "const " + tb + "* b") + ", " + tr +
               "* o, long long n) { for (long long i = AX_I; i < n; i += (long long)blockDim.x * gridDim.x) o[i] = (" + tr + ")(" + expr + "); }\n";
        void* fn = cuFunction(I, src, "axe");
        long long n = (long long)a.n;
        double sd = sv;
        long long si = (long long)sv;
        std::vector<void*> params{&a.dev->ptr, scalar ? (isFloatDT(rt) ? (void*)&sd : (void*)&si) : (void*)&b.dev->ptr, &r.dev->ptr, &n};
        launch1D(I, fn, a.n, params);
        return res;
    }
    std::string ad = hostData(I, a), bd = scalar ? std::string() : hostData(I, b);
    char* rp = hostPtr(r);
    auto body = [&](int64_t k0, int64_t k1, int) {
        for (int64_t k = k0; k < k1; k++) {
            size_t i = (size_t)k;
            if (isFloatDT(rt)) {
                double x = getD(ad.data(), a.dt, i), y = scalar ? sv : getD(bd.data(), b.dt, i);
                if (reflected) std::swap(x, y);
                double z = op == '+' ? x + y : op == '-' ? x - y : op == '*' ? x * y : x / y;
                setD(rp, rt, i, z);
            } else {
                int64_t x = getI(ad.data(), a.dt, i), y = scalar ? (int64_t)sv : getI(bd.data(), b.dt, i);
                if (reflected) std::swap(x, y);
                setI(rp, rt, i, op == '+' ? x + y : op == '-' ? x - y : x * y);
            }
        }
    };
    if (a.n >= (1u << 16)) pool::parallelFor((int64_t)a.n, pool::chunksFor((int64_t)a.n), body);
    else body(0, (int64_t)a.n, 0);
    return res;
}
Value mAdd(Interp& I, Value s, Args& a) { argCount(I, a, 1, 1, "__add__"); return elementwise(I, '+', s, a.pos[0], false); }
Value mSub(Interp& I, Value s, Args& a) { argCount(I, a, 1, 1, "__sub__"); return elementwise(I, '-', s, a.pos[0], false); }
Value mMul(Interp& I, Value s, Args& a) { argCount(I, a, 1, 1, "__mul__"); return elementwise(I, '*', s, a.pos[0], false); }
Value mDiv(Interp& I, Value s, Args& a) { argCount(I, a, 1, 1, "__truediv__"); return elementwise(I, '/', s, a.pos[0], false); }
Value mRSub(Interp& I, Value s, Args& a) { argCount(I, a, 1, 1, "__rsub__"); return elementwise(I, '-', s, a.pos[0], true); }
Value mRDiv(Interp& I, Value s, Args& a) { argCount(I, a, 1, 1, "__rtruediv__"); return elementwise(I, '/', s, a.pos[0], true); }
Value mNeg(Interp& I, Value s, Args& a) { (void)a; return elementwise(I, '*', s, Value::integer(-1), false); }

// redukcje: na GPU redukcja drzewiasta w pamięci współdzielonej (wyniki bloków sumowane na CPU)
double reduce(Interp& I, const Value& self, char kind, size_t* countOut = nullptr) {
    TV t = tv(I, self);
    if (countOut) *countOut = t.n;
    if (t.n == 0) {
        if (kind == '+') return 0;
        I.raise("ValueError", std::string(kind == '<' ? "min" : kind == '>' ? "max" : "mean") + "() pustego tensora");
    }
    if (t.gpu && t.dev->ptr) {
        std::string ty = cname(t.dt);
        std::string init = kind == '+' ? "0.0" : kind == '<' ? "1.0/0.0" : "-1.0/0.0";
        std::string comb = kind == '+' ? "x + y" : kind == '<' ? "(y < x ? y : x)" : "(y > x ? y : x)";
        std::string src = std::string(kPrelude) + "__device__ double comb(double x, double y) { return " + comb + "; }\n"
                          "extern \"C\" __global__ void axr(const " + ty + "* a, double* out, long long n) {\n"
                          "  __shared__ double s[256];\n  double acc = " + init + ";\n"
                          "  for (long long i = AX_I; i < n; i += (long long)blockDim.x * gridDim.x) acc = comb(acc, (double)a[i]);\n"
                          "  s[threadIdx.x] = acc; __syncthreads();\n"
                          "  for (unsigned k = blockDim.x / 2; k > 0; k >>= 1) { if (threadIdx.x < k) s[threadIdx.x] = comb(s[threadIdx.x], s[threadIdx.x + k]); __syncthreads(); }\n"
                          "  if (threadIdx.x == 0) out[blockIdx.x] = s[0];\n}\n";
        void* fn = cuFunction(I, src, "axr");
        Cuda& C = cuda();
        unsigned blocks = std::min<unsigned>(blocksFor(t.n, 256), 1024);
        CUdptr out = 0;
        cuCheck(I, C.MemAlloc(&out, blocks * sizeof(double)), "cuMemAlloc");
        long long n = (long long)t.n;
        std::vector<void*> params{&t.dev->ptr, &out, &n};
        C.CtxSetCurrent(C.ctx);
        CUres r = C.LaunchKernel(fn, blocks, 1, 1, 256, 1, 1, 0, C.stream, params.data(), nullptr);
        std::vector<double> part(blocks);
        if (!r) r = C.StreamSynchronize(C.stream);
        if (!r) r = C.MemcpyDtoH(part.data(), out, blocks * sizeof(double));
        C.MemFree(out);
        cuCheck(I, r, "redukcja");
        double acc = part[0];
        for (unsigned b = 1; b < blocks; b++) acc = kind == '+' ? acc + part[b] : kind == '<' ? std::min(acc, part[b]) : std::max(acc, part[b]);
        return acc;
    }
    std::string d = hostData(I, t);
    double acc = kind == '+' ? 0.0 : getD(d.data(), t.dt, 0);
    for (size_t i = 0; i < t.n; i++) {
        double x = getD(d.data(), t.dt, i);
        acc = kind == '+' ? acc + x : kind == '<' ? std::min(acc, x) : std::max(acc, x);
    }
    return acc;
}
Value numberLike(DT dt, double v) { return isFloatDT(dt) ? Value::flt(v) : Value::integer((int64_t)v); }
Value mSum(Interp& I, Value s, Args& a) { argCount(I, a, 0, 0, "sum"); return numberLike(tv(I, s).dt, reduce(I, s, '+')); }
Value mMin(Interp& I, Value s, Args& a) { argCount(I, a, 0, 0, "min"); return numberLike(tv(I, s).dt, reduce(I, s, '<')); }
Value mMax(Interp& I, Value s, Args& a) { argCount(I, a, 0, 0, "max"); return numberLike(tv(I, s).dt, reduce(I, s, '>')); }
Value mMean(Interp& I, Value s, Args& a) {
    argCount(I, a, 0, 0, "mean");
    size_t n = 0;
    TV t = tv(I, s);
    if (t.n == 0) I.raise("ValueError", "mean() pustego tensora");
    double v = reduce(I, s, '+', &n);
    return Value::flt(v / (double)n);
}

// A @ B (2D): na GPU kernel z akumulacją w double
Value mMatmul(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "__matmul__");
    TV x = tv(I, self), y = tv(I, a.pos[0]);
    if (x.shape.size() != 2 || y.shape.size() != 2) I.raise("ValueError", "@: mnożenie macierzowe wymaga tensorów 2D");
    if (x.shape[1] != y.shape[0]) I.raise("ValueError", "@: niezgodne wymiary (" + std::to_string(x.shape[1]) + " i " + std::to_string(y.shape[0]) + ")");
    if (x.gpu != y.gpu) I.raise("ValueError", "@: tensory na różnych urządzeniach");
    int64_t m = x.shape[0], k = x.shape[1], n = y.shape[1];
    DT rt = promote(x.dt, y.dt);
    if (rt == DT::Bool) rt = DT::I64;
    Value res = newTensor(I, rt, {m, n}, x.gpu);
    TV r = tv(I, res);
    if (x.gpu && r.dev->ptr) {
        std::string src = std::string(kPrelude) + "extern \"C\" __global__ void axmm(const " + cname(x.dt) + "* A, const " + cname(y.dt) + "* B, " + cname(rt) +
                          "* C, long long m, long long k, long long n) {\n"
                          "  long long col = blockIdx.x * (long long)blockDim.x + threadIdx.x, row = blockIdx.y * (long long)blockDim.y + threadIdx.y;\n"
                          "  if (row >= m || col >= n) return;\n  double s = 0;\n"
                          "  for (long long q = 0; q < k; q++) s += (double)A[row * k + q] * (double)B[q * n + col];\n"
                          "  C[row * n + col] = (" + cname(rt) + ")s;\n}\n";
        void* fn = cuFunction(I, src, "axmm");
        Cuda& C = cuda();
        std::vector<void*> params{&x.dev->ptr, &y.dev->ptr, &r.dev->ptr, &m, &k, &n};
        C.CtxSetCurrent(C.ctx);
        unsigned gx = (unsigned)((n + 15) / 16), gy = (unsigned)((m + 15) / 16);
        cuCheck(I, C.LaunchKernel(fn, std::max(1u, gx), std::max(1u, gy), 1, 16, 16, 1, 0, C.stream, params.data(), nullptr), "cuLaunchKernel");
        return res;
    }
    std::string xd = hostData(I, x), yd = hostData(I, y);
    char* rp = hostPtr(r);
    pool::parallelFor(m, pool::chunksFor(m), [&](int64_t r0, int64_t r1, int) {
        for (int64_t i = r0; i < r1; i++)
            for (int64_t j = 0; j < n; j++) {
                double s = 0;
                for (int64_t q = 0; q < k; q++) s += getD(xd.data(), x.dt, (size_t)(i * k + q)) * getD(yd.data(), y.dt, (size_t)(q * n + j));
                setD(rp, rt, (size_t)(i * n + j), s);
            }
    });
    return res;
}

// ======================================================================= kernele @cuda: tłumaczenie na CUDA C
enum class CT : uint8_t { None, Bool, I32, I64, F32, F64, Buf, Shared };
struct KType { CT t = CT::None; DT elem = DT::F32; bool weak = false; int64_t len = 0; };
int rankOf(CT t) { switch (t) { case CT::Bool: return 1; case CT::I32: return 2; case CT::I64: return 3; case CT::F32: return 4; case CT::F64: return 5; default: return 0; } }
bool ctFloat(CT t) { return t == CT::F32 || t == CT::F64; }
const char* ctName(CT t) {
    switch (t) { case CT::Bool: return "bool"; case CT::I32: return "int"; case CT::I64: return "long long"; case CT::F32: return "float"; case CT::F64: return "double"; default: return "void"; }
}
CT fromDT(DT d) { switch (d) { case DT::F32: return CT::F32; case DT::F64: return CT::F64; case DT::I32: return CT::I32; case DT::I64: return CT::I64; default: return CT::Bool; } }
CT joinCT(CT a, CT b) {
    if (a == CT::None) return b;
    if (b == CT::None) return a;
    if (ctFloat(a) || ctFloat(b)) {
        if (a == CT::F64 || b == CT::F64) return CT::F64;
        return CT::F32;
    }
    return rankOf(a) >= rankOf(b) ? a : b;
}
bool scalarType(TypeNode* t, CT& out) {
    if (!t || !t->alts.empty() || t->optional) return false;
    const std::string& n = t->name;
    if (n == "i32" || n == "i16" || n == "i8" || n == "u8" || n == "u16") out = CT::I32;
    else if (n == "i64" || n == "int" || n == "u32" || n == "u64" || n == "isize" || n == "usize") out = CT::I64;
    else if (n == "f32") out = CT::F32;
    else if (n == "f64" || n == "float") out = CT::F64;
    else if (n == "bool") out = CT::Bool;
    else return false;
    return true;
}
bool bufferType(TypeNode* t, DT& elem) {
    if (!t || (t->name != "buffer" && t->name != "tensor" && t->name != "ptr") || t->args.empty()) return false;
    return parseDT(t->args[0]->name, elem);
}

struct KErr { std::string msg; int line; };
[[noreturn]] void kfail(Node* n, const std::string& m) { throw KErr{m, n ? n->line : 0}; }

struct KernelGen {
    Interp& I;
    FuncDecl* d;
    EnvRef closure;
    bool isKernel;
    std::map<int, KType> vars;              // typy zmiennych (połączone ze wszystkich przypisań)
    std::set<int> declared;
    std::vector<std::set<int>> scopes;
    std::string out;
    int ind = 1;
    bool changed = false;
    std::vector<std::pair<FunctionObj*, std::string>>* deviceFns;   // funkcje @device (kolejność emisji)
    std::map<FunctionObj*, std::string>* deviceNames;
    CT retType = CT::None;
    bool usesSync = false;

    KernelGen(Interp& i, FuncDecl* fd, EnvRef env, bool kernel) : I(i), d(fd), closure(std::move(env)), isKernel(kernel) {}

    void line(const std::string& s) { out.append((size_t)ind * 4, ' '); out += s; out += '\n'; }
    std::string vname(int n) { std::string s = "v_"; for (char c : nameOf(n)) s += std::isalnum((unsigned char)c) || c == '_' ? c : '_'; return s; }

    bool findOuter(int name, Value& v) {
        for (EnvRef e = closure; e; e = e->parent) if (auto* var = e->find(name)) { v = var->v; return true; }
        return false;
    }
    bool isGpuCall(Node* cal, std::string& fn) {
        if (cal->k == NK::GenericInst) cal = cal->a;
        if (cal->k != NK::Attr || cal->a->k != NK::Name || nameOf(cal->a->name) != "gpu" || vars.count(cal->a->name)) return false;
        fn = nameOf(cal->name);
        return true;
    }

    struct KX { std::string c; KType t; };
    static KX num(const std::string& c, CT t, bool weak = false) { KX x; x.c = c; x.t.t = t; x.t.weak = weak; return x; }

    std::string dimOf(Node* e, Node* a) {
        if (!a) return "x";
        if (a->k != NK::Int || a->ival < 0 || a->ival > 2) kfail(e, "wymiar w gpu.*_id() musi być literałem 0, 1 albo 2");
        return a->ival == 0 ? "x" : a->ival == 1 ? "y" : "z";
    }

    KX castTo(const KX& x, CT t) { if (x.t.t == t) return x; return num("((" + std::string(ctName(t)) + ")(" + x.c + "))", t); }

    KX binary(int op, KX a, KX b, Node* e) {
        if (a.t.t == CT::Buf || b.t.t == CT::Buf || a.t.t == CT::Shared || b.t.t == CT::Shared) kfail(e, "operator na buforze (użyj indeksu)");
        // słaby literał zmiennoprzecinkowy przyjmuje typ drugiego operandu (x * 2.0 dla f32 zostaje w f32)
        if (a.t.weak && b.t.t == CT::F32) { a.c += "f"; a.t.t = CT::F32; }
        if (b.t.weak && a.t.t == CT::F32) { b.c += "f"; b.t.t = CT::F32; }
        CT j = joinCT(a.t.t == CT::Bool ? CT::I32 : a.t.t, b.t.t == CT::Bool ? CT::I32 : b.t.t);
        switch (op) {
            case OP_ADD: return num("(" + a.c + " + " + b.c + ")", j);
            case OP_SUB: return num("(" + a.c + " - " + b.c + ")", j);
            case OP_MUL: return num("(" + a.c + " * " + b.c + ")", j);
            case OP_DIV: return num("ax_div(" + a.c + ", " + b.c + ")", ctFloat(j) ? j : CT::F64);
            case OP_FLOORDIV: return num("ax_floordiv(" + a.c + ", " + b.c + ")", ctFloat(j) ? CT::F64 : j);
            case OP_MOD: return num("ax_mod(" + castTo(a, j).c + ", " + castTo(b, j).c + ")", j);
            case OP_POW:
                if (!ctFloat(j)) return num("ax_ipow(" + a.c + ", " + b.c + ")", CT::I64);
                return num("pow(" + castTo(a, j).c + ", " + castTo(b, j).c + ")", j);
            case OP_BAND: return num("(" + a.c + " & " + b.c + ")", j);
            case OP_BOR: return num("(" + a.c + " | " + b.c + ")", j);
            case OP_BXOR: return num("(" + a.c + " ^ " + b.c + ")", j);
            case OP_SHL: return num("(" + a.c + " << " + b.c + ")", j);
            case OP_SHR: return num("(" + a.c + " >> " + b.c + ")", j);
            case OP_EQ: return num("(" + a.c + " == " + b.c + ")", CT::Bool);
            case OP_NE: return num("(" + a.c + " != " + b.c + ")", CT::Bool);
            case OP_LT: return num("(" + a.c + " < " + b.c + ")", CT::Bool);
            case OP_LE: return num("(" + a.c + " <= " + b.c + ")", CT::Bool);
            case OP_GT: return num("(" + a.c + " > " + b.c + ")", CT::Bool);
            case OP_GE: return num("(" + a.c + " >= " + b.c + ")", CT::Bool);
            default: kfail(e, std::string("operator '") + opName(op) + "' w kernelu");
        }
    }

    KX call(Node* e) {
        std::vector<Node*> args;
        for (Node* a : e->list) { if (a->k != NK::ArgPos) kfail(e, "argumenty nazwane w kernelu"); args.push_back(a->a); }
        std::string g;
        if (isGpuCall(e->a, g)) {
            auto dim = [&]() { return dimOf(e, args.empty() ? nullptr : args[0]); };
            if (g == "global_id") { std::string d0 = dim(); return num("((int)(blockIdx." + d0 + " * blockDim." + d0 + " + threadIdx." + d0 + "))", CT::I32); }
            if (g == "local_id" || g == "thread_id") return num("((int)threadIdx." + dim() + ")", CT::I32);
            if (g == "block_id") return num("((int)blockIdx." + dim() + ")", CT::I32);
            if (g == "block_dim") return num("((int)blockDim." + dim() + ")", CT::I32);
            if (g == "grid_dim") return num("((int)gridDim." + dim() + ")", CT::I32);
            if (g == "sync_threads") { usesSync = true; return num("__syncthreads()", CT::None); }
            if (g == "atomic_add" || g == "atomic_max" || g == "atomic_min") {
                if (args.size() != 3) kfail(e, "gpu." + g + "(bufor, indeks, wartość)");
                KX buf = expr(args[0]), idx = expr(args[1]), v = expr(args[2]);
                if (buf.t.t != CT::Buf && buf.t.t != CT::Shared) kfail(e, "gpu." + g + ": pierwszy argument musi być buforem");
                CT et = fromDT(buf.t.elem);
                std::string f = g == "atomic_add" ? "atomicAdd" : g == "atomic_max" ? "atomicMax" : "atomicMin";
                if (g != "atomic_add" && ctFloat(et)) kfail(e, "gpu." + g + " tylko dla liczb całkowitych");
                if (et == CT::I64) {   // atomicAdd dla 64 bitów: unsigned long long
                    if (g != "atomic_add") kfail(e, "gpu." + g + " dla i64 nie jest obsługiwane");
                    return num("((long long)atomicAdd((unsigned long long*)&" + buf.c + "[" + idx.c + "], (unsigned long long)(" + v.c + ")))", CT::I64);
                }
                return num(f + "(&" + buf.c + "[" + idx.c + "], (" + ctName(et) + ")(" + v.c + "))", et);
            }
            kfail(e, "gpu." + g + "() nie jest dostępne w kernelu");
        }
        // funkcje matematyczne i konwersje
        std::string n;
        if (e->a->k == NK::Name && !vars.count(e->a->name)) n = nameOf(e->a->name);
        else if (e->a->k == NK::Attr && e->a->a->k == NK::Name && nameOf(e->a->a->name) == "math") n = nameOf(e->a->name);
        static const std::set<std::string> m1 = {"sqrt", "sin", "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh", "exp", "log", "log10", "log2", "floor", "ceil", "trunc", "fabs"};
        if (m1.count(n)) {
            if (args.size() != 1) kfail(e, n + "() wymaga jednego argumentu");
            KX x = expr(args[0]);
            CT t = x.t.t == CT::F32 ? CT::F32 : CT::F64;
            return num(n + "(" + castTo(x, t).c + ")", t);
        }
        if (n == "pow" || n == "atan2" || n == "hypot") {
            if (args.size() != 2) kfail(e, n + "() wymaga dwóch argumentów");
            KX a = expr(args[0]), b = expr(args[1]);
            CT t = a.t.t == CT::F32 && b.t.t == CT::F32 ? CT::F32 : CT::F64;
            return num(n + "(" + castTo(a, t).c + ", " + castTo(b, t).c + ")", t);
        }
        if (n == "abs") { if (args.size() != 1) kfail(e, "abs() wymaga jednego argumentu"); KX x = expr(args[0]); return num("ax_abs(" + x.c + ")", x.t.t); }
        if (n == "min" || n == "max") {
            if (args.size() != 2) kfail(e, n + "() w kernelu wymaga dwóch argumentów");
            KX a = expr(args[0]), b = expr(args[1]);
            return num("ax_" + n + "(" + a.c + ", " + b.c + ")", joinCT(a.t.t, b.t.t));
        }
        if (n == "int" || n == "i64") { KX x = expr(args.at(0)); return castTo(x, CT::I64); }
        if (n == "i32") { KX x = expr(args.at(0)); return castTo(x, CT::I32); }
        if (n == "float" || n == "f64") { KX x = expr(args.at(0)); return castTo(x, CT::F64); }
        if (n == "f32") { KX x = expr(args.at(0)); return castTo(x, CT::F32); }
        if (n == "bool") { KX x = expr(args.at(0)); return num("((" + x.c + ") != 0)", CT::Bool); }
        // funkcje @device (zwykłe funkcje z pełnymi adnotacjami typów)
        if (e->a->k == NK::Name) {
            Value fv;
            if (findOuter(e->a->name, fv) && isKind(fv, Kind::Function)) {
                auto* f = as<FunctionObj>(fv);
                std::string cn = deviceFunction(f, e);
                std::string c = cn + "(";
                for (size_t i = 0; i < args.size(); i++) c += (i ? ", " : "") + expr(args[i]).c;
                CT rt = CT::None;
                if (f->decl->ret && f->decl->ret->name != "none") scalarType(f->decl->ret, rt);
                return num(c + ")", rt);
            }
        }
        kfail(e, "wywołanie '" + (n.empty() ? std::string("?") : n) + "' w kernelu (dozwolone: gpu.*, funkcje matematyczne, funkcje z adnotacjami typów)");
    }
    std::string deviceFunction(FunctionObj* f, Node* at);

    KX expr(Node* e) {
        switch (e->k) {
            case NK::Int:
                if (e->ival >= INT32_MIN && e->ival <= INT32_MAX) return num(std::to_string(e->ival), CT::I32);
                return num(std::to_string(e->ival) + "LL", CT::I64);
            case NK::Float: {
                char b[40];
                std::snprintf(b, sizeof b, "%.17g", e->s == "f32" ? (double)(float)e->fval : e->fval);
                std::string s = b;
                if (s.find_first_of(".eEn") == std::string::npos) s += ".0";
                if (e->s == "f32") return num(s + "f", CT::F32);
                if (e->s == "i") kfail(e, "liczby zespolone w kernelu");
                return num(s, CT::F64, true);
            }
            case NK::True: return num("true", CT::Bool);
            case NK::False: return num("false", CT::Bool);
            case NK::Name: {
                auto it = vars.find(e->name);
                if (it != vars.end()) { KX x; x.c = vname(e->name); x.t = it->second; x.t.weak = false; return x; }
                Value v;
                if (findOuter(e->name, v)) {   // stałe z modułu wstawiane jako wartości
                    if (v.isBool()) return num(v.b ? "true" : "false", CT::Bool);
                    if (v.isInt()) return num(std::to_string(v.i) + "LL", CT::I64);
                    if (v.isFloat()) { char b[40]; std::snprintf(b, sizeof b, "%.17g", v.f); std::string s = b; if (s.find_first_of(".eEn") == std::string::npos) s += ".0"; return num(s, CT::F64, true); }
                }
                kfail(e, "nazwa '" + nameOf(e->name) + "' w kernelu (dozwolone: parametry, zmienne lokalne, stałe liczbowe modułu)");
            }
            case NK::Attr: {
                if (e->a->k == NK::Name && nameOf(e->a->name) == "math") {
                    std::string n = nameOf(e->name);
                    if (n == "pi") return num("3.141592653589793", CT::F64, true);
                    if (n == "e") return num("2.718281828459045", CT::F64, true);
                }
                kfail(e, "atrybut w kernelu");
            }
            case NK::Unary: {
                KX a = expr(e->a);
                if (e->op == OP_NEG) { a.c = "(-" + a.c + ")"; return a; }
                if (e->op == OP_POS) return a;
                return num("(~" + a.c + ")", a.t.t);
            }
            case NK::Not: { KX a = expr(e->a); return num("(!(" + a.c + "))", CT::Bool); }
            case NK::And: case NK::Or: {
                KX a = expr(e->a), b = expr(e->b);
                return num("(" + a.c + (e->k == NK::And ? " && " : " || ") + b.c + ")", CT::Bool);
            }
            case NK::Compare: {
                std::string c;
                for (size_t i = 0; i + 1 < e->list.size(); i++) {
                    KX a = expr(e->list[i]), b = expr(e->list[i + 1]);
                    c += (i ? " && " : "") + binary(e->names[i], a, b, e).c;
                }
                return num("(" + c + ")", CT::Bool);
            }
            case NK::Binary: { KX a = expr(e->a); KX b = expr(e->b); return binary(e->op, a, b, e); }
            case NK::Ternary: {
                KX c = expr(e->b), a = expr(e->a), b = expr(e->c);
                CT t = joinCT(a.t.t, b.t.t);
                return num("((" + c.c + ") ? " + castTo(a, t).c + " : " + castTo(b, t).c + ")", t);
            }
            case NK::Index: {
                KX b = expr(e->a);
                if (b.t.t != CT::Buf && b.t.t != CT::Shared) kfail(e, "indeksowanie wartości, która nie jest buforem");
                if (e->list.size() != 1 || e->list[0]->k == NK::Slice) kfail(e, "bufor ma jeden indeks (płaski)");
                KX i = expr(e->list[0]);
                return num(b.c + "[" + i.c + "]", fromDT(b.t.elem));
            }
            case NK::Call: return call(e);
            default: break;
        }
        kfail(e, "konstrukcja nieobsługiwana w kernelu (dozwolone: liczby, bufory, gpu.*, funkcje matematyczne)");
    }

    bool isSharedAlloc(Node* rhs, KType& kt) {
        if (rhs->k != NK::Call || rhs->a->k != NK::GenericInst) return false;
        std::string g;
        if (!isGpuCall(rhs->a, g) || g != "shared") return false;
        TypeNode* tn = rhs->a->type;
        if (!tn || tn->args.size() != 2) kfail(rhs, "gpu.shared<typ, rozmiar>()");
        DT el;
        if (!parseDT(tn->args[0]->name, el)) kfail(rhs, "gpu.shared: nieobsługiwany typ '" + tn->args[0]->name + "'");
        char* endp = nullptr;
        long long n = std::strtoll(tn->args[1]->name.c_str(), &endp, 10);
        if (!endp || *endp || n <= 0) kfail(rhs, "gpu.shared: rozmiar musi być dodatnią liczbą");
        kt.t = CT::Shared;
        kt.elem = el;
        kt.len = n;
        return true;
    }

    void noteVar(int name, CT t, Node* at) {
        if (t == CT::None) kfail(at, "nie można ustalić typu zmiennej '" + nameOf(name) + "'");
        KType& k = vars[name];
        if (k.t == CT::Buf || k.t == CT::Shared) kfail(at, "przypisanie do bufora '" + nameOf(name) + "'");
        CT nt = joinCT(k.t, t);
        if (nt != k.t) { k.t = nt; changed = true; }
    }
    bool isDeclared(int name) { for (auto& s : scopes) if (s.count(name)) return true; return false; }

    void assignName(int name, Node* rhs, Node* at) {
        KType sh;
        if (isSharedAlloc(rhs, sh)) {
            if (vars.count(name) && vars[name].t != CT::Shared) kfail(at, "zmienna '" + nameOf(name) + "' ma już inny typ");
            vars[name] = sh;
            line("__shared__ " + std::string(cname(sh.elem)) + " " + vname(name) + "[" + std::to_string(sh.len) + "];");
            scopes.back().insert(name);
            return;
        }
        KX v = expr(rhs);
        noteVar(name, v.t.t, at);
        CT t = vars[name].t;
        std::string val = castTo(v, t).c;
        if (!isDeclared(name)) { line(std::string(ctName(t)) + " " + vname(name) + " = " + val + ";"); scopes.back().insert(name); }
        else line(vname(name) + " = " + val + ";");
    }

    void block(Node* b) {
        scopes.emplace_back();
        for (Node* s : b->list) stmt(s);
        scopes.pop_back();
    }
    void braced(Node* b) { ind++; block(b); ind--; }

    void stmt(Node* s) {
        switch (s->k) {
            case NK::Pass: return;
            case NK::ExprStmt: { KX x = expr(s->a); line(x.c + ";"); return; }
            case NK::Assign: {
                if (s->list.size() != 1) kfail(s, "wielokrotne przypisanie w kernelu");
                Node* t = s->list[0];
                if (t->k == NK::Name) { assignName(t->name, s->a, s); return; }
                if (t->k == NK::Index) {
                    KX lv = expr(t), v = expr(s->a);
                    line(lv.c + " = " + castTo(v, lv.t.t).c + ";");
                    return;
                }
                kfail(s, "cel przypisania w kernelu (zmienna albo element bufora)");
            }
            case NK::AugAssign: {
                KX lv = expr(s->a), rhs = expr(s->b);
                KX r = binary(s->op, lv, rhs, s);
                if (s->a->k == NK::Name) {
                    noteVar(s->a->name, r.t.t, s);
                    line(vname(s->a->name) + " = " + castTo(r, vars[s->a->name].t).c + ";");
                } else line(lv.c + " = " + castTo(r, lv.t.t).c + ";");
                return;
            }
            case NK::Decl: {
                CT t;
                if (!scalarType(s->type, t)) kfail(s, "typ zmiennej w kernelu (i32, i64, f32, f64, bool)");
                vars[s->name].t = t;
                std::string init = s->a ? castTo(expr(s->a), t).c : "0";
                line(std::string(ctName(t)) + " " + vname(s->name) + " = " + init + ";");
                scopes.back().insert(s->name);
                return;
            }
            case NK::If: {
                for (size_t i = 0; i < s->list.size(); i++) {
                    KX c = expr(s->list[i]);
                    line((i == 0 ? "if (" : "} else if (") + c.c + ") {");
                    braced(s->list2[i]);
                }
                if (s->c) { line("} else {"); braced(s->c); }
                line("}");
                return;
            }
            case NK::While: { KX c = expr(s->a); line("while (" + c.c + ") {"); braced(s->b); line("}"); return; }
            case NK::For: {
                if (s->a->k != NK::Name || s->flag) kfail(s, "pętla for w kernelu: for i in a to b / range(...)");
                Node* it = s->b;
                KX lo, hi, st;
                bool incl;
                if (it->k == NK::Range && it->flag) {
                    lo = expr(it->a); hi = expr(it->b); st = it->c ? expr(it->c) : num("1", CT::I32); incl = true;
                } else if (it->k == NK::Call && it->a->k == NK::Name && nameOf(it->a->name) == "range") {
                    std::vector<KX> as_;
                    for (Node* a : it->list) as_.push_back(expr(a->a));
                    if (as_.empty() || as_.size() > 3) kfail(s, "range() w kernelu");
                    lo = as_.size() == 1 ? num("0", CT::I32) : as_[0];
                    hi = as_.size() == 1 ? as_[0] : as_[1];
                    st = as_.size() == 3 ? as_[2] : num("1", CT::I32);
                    incl = false;
                } else kfail(s, "pętla for w kernelu tylko po zakresach liczb całkowitych");
                CT t = joinCT(joinCT(lo.t.t, hi.t.t), st.t.t);
                if (ctFloat(t)) kfail(s, "zakres zmiennoprzecinkowy w kernelu");
                vars[s->a->name].t = joinCT(vars[s->a->name].t, t);
                t = vars[s->a->name].t;
                std::string v = vname(s->a->name), stc = castTo(st, t).c, hic = castTo(hi, t).c;
                bool posLit = s->b->k == NK::Range ? (!it->c || (it->c->k == NK::Int && it->c->ival > 0)) : (it->list.size() < 3 || (it->list[2]->a->k == NK::Int && it->list[2]->a->ival > 0));
                std::string cond = posLit ? v + (incl ? " <= " : " < ") + hic
                                          : "(" + stc + " > 0 ? " + v + (incl ? " <= " : " < ") + hic + " : " + v + (incl ? " >= " : " > ") + hic + ")";
                line("for (" + std::string(ctName(t)) + " " + v + " = " + castTo(lo, t).c + "; " + cond + "; " + v + " += " + stc + ") {");
                scopes.emplace_back();
                scopes.back().insert(s->a->name);
                ind++;
                block(s->c);
                ind--;
                scopes.pop_back();
                line("}");
                return;
            }
            case NK::Break: line("break;"); return;
            case NK::Continue: line("continue;"); return;
            case NK::Return:
                if (isKernel) { if (s->a) kfail(s, "kernel @cuda nie zwraca wartości (zapisz wynik do bufora)"); line("return;"); return; }
                if (!s->a) { line("return;"); return; }
                { KX v = expr(s->a); line("return " + (retType == CT::None ? v.c : castTo(v, retType).c) + ";"); }
                return;
            case NK::Block: line("{"); braced(s); line("}"); return;
            default: break;
        }
        kfail(s, "instrukcja nieobsługiwana w kernelu (try, with, raise, klasy, listy...)");
    }

    // sygnatura z adnotacji typów parametrów
    std::string signature(const std::string& cn, std::vector<KType>& params) {
        std::string sig = "(";
        for (size_t i = 0; i < d->params.size(); i++) {
            const Param& p = d->params[i];
            if (p.kind != ParamKind::Normal) kfail(d->body, "parametry *args / **kwargs w kernelu");
            KType kt;
            DT el;
            CT st;
            if (bufferType(p.type, el)) { kt.t = CT::Buf; kt.elem = el; sig += std::string(i ? ", " : "") + cname(el) + "* __restrict__ " + vname(p.name); }
            else if (scalarType(p.type, st)) { kt.t = st; sig += std::string(i ? ", " : "") + ctName(st) + " " + vname(p.name); }
            else kfail(d->body, "parametr '" + nameOf(p.name) + "' kernela wymaga typu: buffer<f32> / buffer<f64> / buffer<i32> / buffer<i64>, i32, i64, f32, f64, bool");
            vars[p.name] = kt;
            params.push_back(kt);
        }
        (void)cn;
        return sig + ")";
    }

    std::string generate(const std::string& cn, std::vector<KType>& params) {
        std::string sig = signature(cn, params);
        std::map<int, KType> base = vars;
        // typy zmiennych lokalnych: kilka przejść (typ = złączenie typów wszystkich przypisań)
        for (int pass = 0; pass < 8; pass++) {
            changed = false;
            out.clear();
            scopes.assign(1, {});
            for (auto& kv : base) scopes[0].insert(kv.first);
            if (d->exprBody) {
                KX v = expr(d->body);
                if (isKernel) kfail(d->body, "kernel nie może być wyrażeniem");
                line("return " + (retType == CT::None ? v.c : castTo(v, retType).c) + ";");
            } else block(d->body);
            if (!changed) break;
        }
        std::string head = isKernel ? "extern \"C\" __global__ void " + cn : std::string("__device__ ") + ctName(retType == CT::None ? CT::None : retType) + " " + cn;
        return head + sig + " {\n" + out + "}\n";
    }
};

std::string KernelGen::deviceFunction(FunctionObj* f, Node* at) {
    auto it = deviceNames->find(f);
    if (it != deviceNames->end()) return it->second;
    if (f->decl->isMethod || f->decl->isAsync || f->decl->hasYield) kfail(at, "funkcja '" + f->decl->name + "' nie może być wywołana w kernelu");
    std::string cn = "axd_" + std::to_string(deviceNames->size()) + "_";
    for (char c : f->decl->name) cn += std::isalnum((unsigned char)c) ? c : '_';
    (*deviceNames)[f] = cn;
    KernelGen g(I, f->decl, f->closure, false);
    g.deviceFns = deviceFns;
    g.deviceNames = deviceNames;
    if (f->decl->ret && f->decl->ret->name != "none" && !scalarType(f->decl->ret, g.retType)) kfail(at, "funkcja '" + f->decl->name + "': typ wyniku musi być liczbą");
    if (!f->decl->ret) kfail(at, "funkcja '" + f->decl->name + "' wywoływana w kernelu wymaga typu wyniku, np. fun(f32) " + f->decl->name + "(...)");
    std::vector<KType> ps;
    std::string code = g.generate(cn, ps);
    usesSync = usesSync || g.usesSync;
    deviceFns->emplace_back(f, code);
    return cn;
}

// ---- obiekt kernela (@cuda)
struct KernelInfo {
    std::string src, cname;
    std::vector<KType> params;
    bool usesSync = false;
    std::string error;
    bool built = false;
};
std::map<FuncDecl*, KernelInfo> g_kernels;

KernelInfo& kernelInfo(Interp& I, FunctionObj* f) {
    KernelInfo& k = g_kernels[f->decl];
    if (k.built) return k;
    k.built = true;
    std::vector<std::pair<FunctionObj*, std::string>> devFns;
    std::map<FunctionObj*, std::string> devNames;
    try {
        k.cname = "axk_";
        for (char c : f->decl->name) k.cname += std::isalnum((unsigned char)c) ? c : '_';
        KernelGen g(I, f->decl, f->closure, true);
        g.deviceFns = &devFns;
        g.deviceNames = &devNames;
        std::string body = g.generate(k.cname, k.params);
        k.usesSync = g.usesSync;
        std::string src = kPrelude;
        for (auto& df : devFns) {   // deklaracje funkcji @device przed użyciem
            size_t br = df.second.find(" {\n");
            src += df.second.substr(0, br) + ";\n";
        }
        for (auto& df : devFns) src += df.second;
        k.src = src + body;
    } catch (KErr& e) {
        k.error = e.msg + (e.line ? " (linia " + std::to_string(e.line) + ")" : "");
    }
    return k;
}

FunctionObj* kernelFn(Interp& I, const Value& k) {
    if (!(g_kernelCls && isKind(k, Kind::Instance) && as<InstanceObj>(k)->cls == g_kernelCls))
        I.raise("TypeError", "cuda.launch(): pierwszym argumentem musi być funkcja @cuda");
    return as<FunctionObj>(F(k, "__fn__"));
}

// @cuda: zamienia funkcję w kernel (wywoływany przez cuda.launch)
Value cudaDecorate(Interp& I, Value, Args& a) {
    if (a.pos.size() != 1 || !a.kw.empty()) I.raise("TypeError", "@cuda stosuje się bez argumentów do funkcji");
    if (!isKind(a.pos[0], Kind::Function)) I.raise("TypeError", "@cuda można zastosować tylko do funkcji");
    auto* f = as<FunctionObj>(a.pos[0]);
    if (f->decl->isMethod || f->decl->isAsync || f->decl->hasYield) I.raise("TypeError", "@cuda: kernel musi być zwykłą funkcją 'fun'");
    Value k = newInst(I, g_kernelCls);
    F(k, "__fn__") = a.pos[0];
    F(k, "name") = mkStr(f->decl->name);
    return k;
}
Value kernelCall(Interp& I, Value self, Args&) {
    I.raise("TypeError", "kernel '" + I.str(F(self, "name")) + "' uruchamia się przez cuda.launch(kernel, grid = ..., block = ...)(argumenty)");
}
Value kernelSource(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "source");
    KernelInfo& k = kernelInfo(I, as<FunctionObj>(F(self, "__fn__")));
    if (!k.error.empty()) I.raise("TypeError", "@cuda: " + k.error);
    return mkStr(k.src);
}
Value kernelRepr(Interp& I, Value self, Args&) { return mkStr("<kernel @cuda " + I.str(F(self, "name")) + ">"); }

// ---- emulacja kernela na CPU (interpreter): stan bieżącego wątku GPU
struct Dim3 { int64_t x = 1, y = 1, z = 1; int64_t total() const { return x * y * z; } };
struct Emu {
    bool active = false;
    Dim3 grid, block, bid, tid;
    std::vector<Value>* shared = nullptr;   // pamięć współdzielona bloku
    size_t sharedNext = 0;
    int arrived = 0, generation = 0, blockSize = 0, finished = 0;
};
Emu g_emu;

int64_t dimInt(Interp& I, const Value& v, const char* what) {
    if (v.isInt()) return v.i;
    if (v.isFloat() && std::floor(v.f) == v.f && std::fabs(v.f) < 9e15) return (int64_t)v.f;   // (n + 255) / 256 daje float
    I.raise("TypeError", std::string(what) + ": wymiary muszą być liczbami całkowitymi");
}
Dim3 dim3Of(Interp& I, const Value& v, const char* what) {
    Dim3 d;
    if (v.isInt() || v.isFloat()) { d.x = dimInt(I, v, what); return d; }
    if (isKind(v, Kind::Tuple) || isKind(v, Kind::List)) {
        auto& it = isKind(v, Kind::Tuple) ? as<TupleObj>(v)->items : as<ListObj>(v)->items;
        if (it.empty() || it.size() > 3) I.raise("ValueError", std::string(what) + " ma od 1 do 3 wymiarów");
        int64_t* f[3] = {&d.x, &d.y, &d.z};
        for (size_t i = 0; i < it.size(); i++) *f[i] = dimInt(I, it[i], what);
        return d;
    }
    I.raise("TypeError", std::string(what) + " musi być liczbą albo krotką (x, y, z)");
}

int64_t emuDim(Interp& I, const Args& a, const char* fn) {
    if (a.pos.size() > 1) I.raise("TypeError", std::string("gpu.") + fn + "(wymiar)");
    int64_t d = a.pos.empty() ? 0 : a.pos[0].isInt() ? a.pos[0].i : -1;
    if (d < 0 || d > 2) I.raise("ValueError", std::string("gpu.") + fn + "(): wymiar 0, 1 albo 2");
    return d;
}
int64_t pick(const Dim3& d, int64_t k) { return k == 0 ? d.x : k == 1 ? d.y : d.z; }
void needEmu(Interp& I, const char* fn) { if (!g_emu.active) I.raise("RuntimeError", std::string("gpu.") + fn + "() działa tylko wewnątrz kernela @cuda"); }
Value gGlobalId(Interp& I, Value, Args& a) { needEmu(I, "global_id"); int64_t d = emuDim(I, a, "global_id"); return Value::integer(pick(g_emu.bid, d) * pick(g_emu.block, d) + pick(g_emu.tid, d)); }
Value gLocalId(Interp& I, Value, Args& a) { needEmu(I, "local_id"); return Value::integer(pick(g_emu.tid, emuDim(I, a, "local_id"))); }
Value gBlockId(Interp& I, Value, Args& a) { needEmu(I, "block_id"); return Value::integer(pick(g_emu.bid, emuDim(I, a, "block_id"))); }
Value gBlockDim(Interp& I, Value, Args& a) { needEmu(I, "block_dim"); return Value::integer(pick(g_emu.block, emuDim(I, a, "block_dim"))); }
Value gGridDim(Interp& I, Value, Args& a) { needEmu(I, "grid_dim"); return Value::integer(pick(g_emu.grid, emuDim(I, a, "grid_dim"))); }
Value gSync(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 0, "sync_threads");
    needEmu(I, "sync_threads");
    if (g_emu.blockSize <= 1) return Value();
    // bariera: wątki bloku są zadaniami planisty; ostatni przybyły zwalnia pozostałe
    Emu saved = g_emu;
    int gen = g_emu.generation;
    if (++g_emu.arrived + g_emu.finished >= g_emu.blockSize) { g_emu.arrived = 0; g_emu.generation++; }
    else schedWait(I, [gen] { return g_emu.generation != gen; }, 0);
    // przywrócenie stanu tego wątku (inne wątki zmieniały bid / tid)
    int arrived = g_emu.arrived, generation = g_emu.generation, finished = g_emu.finished;
    g_emu = saved;
    g_emu.arrived = arrived; g_emu.generation = generation; g_emu.finished = finished;
    return Value();
}
Value gShared(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "shared");
    needEmu(I, "shared");
    std::string spec = isKind(self, Kind::Str) ? as<StrObj>(self)->s : "";
    size_t comma = spec.find(',');
    DT dt;
    if (comma == std::string::npos || !parseDT(spec.substr(0, comma), dt)) I.raise("TypeError", "gpu.shared<typ, rozmiar>()");
    int64_t n = std::atoll(spec.substr(comma + 1).c_str());
    if (n <= 0) I.raise("ValueError", "gpu.shared: rozmiar musi być dodatni");
    auto& sh = *g_emu.shared;
    if (g_emu.sharedNext < sh.size()) return sh[g_emu.sharedNext++];
    Value t = newTensor(I, dt, {n}, false);
    sh.push_back(t);
    g_emu.sharedNext++;
    return t;
}
Value gAtomic(Interp& I, Value self, Args& a) {
    argCount(I, a, 3, 3, "atomic");
    std::string kind = as<StrObj>(self)->s;
    TV t = tv(I, a.pos[0]);
    size_t i = flatIndex(I, t, a.pos[1]);
    char* p = hostPtr(t);
    if (!p) I.raise("RuntimeError", "gpu.atomic_*: emulacja wymaga tensora w pamięci CPU / emulowanego GPU");
    Value old = elemValue(t.dt, p, i);
    if (!a.pos[2].isNum()) I.raise("TypeError", "gpu.atomic_*: wartość musi być liczbą");
    if (isFloatDT(t.dt)) {
        double o = getD(p, t.dt, i), v = a.pos[2].num();
        setD(p, t.dt, i, kind == "add" ? o + v : kind == "max" ? std::max(o, v) : std::min(o, v));
    } else {
        int64_t o = getI(p, t.dt, i), v = (int64_t)a.pos[2].num();
        setI(p, t.dt, i, kind == "add" ? o + v : kind == "max" ? std::max(o, v) : std::min(o, v));
    }
    return old;
}

bool astUses(Node* n, const char* gpuFn) {
    if (!n) return false;
    if (n->k == NK::Attr && n->a && n->a->k == NK::Name && nameOf(n->a->name) == "gpu" && nameOf(n->name) == gpuFn) return true;
    for (Node* c : {n->a, n->b, n->c, n->d}) if (astUses(c, gpuFn)) return true;
    for (Node* c : n->list) if (astUses(c, gpuFn)) return true;
    for (Node* c : n->list2) if (astUses(c, gpuFn)) return true;
    return false;
}

void emulateLaunch(Interp& I, FunctionObj* f, const Dim3& grid, const Dim3& block, const std::vector<Value>& args) {
    for (auto& v : args)
        if (isTensor(v)) { TV t = tv(I, v); if (t.gpu && t.dev->ptr) I.raise("RuntimeError", "emulacja kernela: tensor jest na prawdziwym GPU (użyj .to(cpu))"); }
    bool sync = astUses(f->decl->body, "sync_threads");
    Emu saved = g_emu;
    g_emu = Emu{};
    g_emu.active = true;
    g_emu.grid = grid;
    g_emu.block = block;
    std::vector<Value> shared;
    try {
        for (int64_t bz = 0; bz < grid.z; bz++)
            for (int64_t by = 0; by < grid.y; by++)
                for (int64_t bx = 0; bx < grid.x; bx++) {
                    shared.clear();
                    g_emu.shared = &shared;
                    g_emu.bid = Dim3{bx, by, bz};
                    if (!sync) {
                        for (int64_t tz = 0; tz < block.z; tz++)
                            for (int64_t ty = 0; ty < block.y; ty++)
                                for (int64_t tx = 0; tx < block.x; tx++) {
                                    g_emu.tid = Dim3{tx, ty, tz};
                                    g_emu.sharedNext = 0;
                                    Args ca;
                                    ca.pos = args;
                                    I.callFunction(f, ca, nullptr);
                                }
                        continue;
                    }
                    // z barierą: każdy wątek bloku jako zadanie planisty
                    g_emu.blockSize = (int)block.total();
                    g_emu.arrived = 0;
                    g_emu.finished = 0;
                    std::vector<Value> tasks;
                    for (int64_t tz = 0; tz < block.z; tz++)
                        for (int64_t ty = 0; ty < block.y; ty++)
                            for (int64_t tx = 0; tx < block.x; tx++) {
                                Dim3 tid{tx, ty, tz}, bid{bx, by, bz};
                                Interp* ip = &I;
                                tasks.push_back(schedSpawn(I, [ip, f, args, tid, bid, &shared]() -> Value {
                                    g_emu.tid = tid;
                                    g_emu.bid = bid;
                                    g_emu.shared = &shared;
                                    g_emu.sharedNext = 0;
                                    Args ca;
                                    ca.pos = args;
                                    Value r = ip->callFunction(f, ca, nullptr);
                                    // wątek zakończony: nie czeka już na barierze
                                    g_emu.finished++;
                                    if (g_emu.arrived > 0 && g_emu.arrived + g_emu.finished >= g_emu.blockSize) { g_emu.arrived = 0; g_emu.generation++; }
                                    return r;
                                }, "gpu-wątek"));
                            }
                    for (auto& t : tasks) schedAwait(I, t);
                }
    } catch (...) {
        g_emu = saved;
        throw;
    }
    g_emu = saved;
}

// ---- uruchamianie: cuda.launch(kernel, grid = ..., block = ..., shared = 0)(argumenty) -> Task
Value doLaunch(Interp& I, const Value& kernel, const Dim3& grid, const Dim3& block, Args& a) {
    FunctionObj* f = kernelFn(I, kernel);
    FuncDecl* d = f->decl;
    if (a.pos.size() != d->params.size() || !a.kw.empty())
        I.raise("TypeError", "kernel '" + d->name + "' oczekuje " + std::to_string(d->params.size()) + " argumentów pozycyjnych");
    if (grid.total() <= 0 || block.total() <= 0) I.raise("ValueError", "cuda.launch: grid i block muszą być dodatnie");
    bool anyReal = false, anyHost = false;
    for (auto& v : a.pos) if (isTensor(v)) { TV t = tv(I, v); if (t.gpu && t.dev->ptr) anyReal = true; else anyHost = true; }
    if (anyReal && anyHost) I.raise("ValueError", "cuda.launch: wszystkie tensory muszą być na GPU (.to(gpu))");
    auto task = std::make_shared<TaskObj>();
    task->name = "cuda:" + d->name;
    KernelInfo& k = kernelInfo(I, f);   // ten sam podzbiór języka z GPU i w emulacji (przenośność programów)
    if (!k.error.empty()) I.raise("TypeError", "@cuda '" + d->name + "': " + k.error);
    if (!anyReal) {
        // emulacja (brak GPU, cuda.emulate(true) albo tensory w pamięci CPU)
        for (size_t i = 0; i < d->params.size(); i++) {
            DT el;
            if (bufferType(d->params[i].type, el) && !isTensor(a.pos[i])) I.raise("TypeError", "kernel '" + d->name + "': argument '" + nameOf(d->params[i].name) + "' musi być tensorem");
        }
        emulateLaunch(I, f, grid, block, a.pos);
        task->result = Value();
        return Value::obj(task);
    }
    if (block.total() > cuda().maxThreads) I.raise("ValueError", "cuda.launch: block ma " + std::to_string(block.total()) + " wątków (maksimum urządzenia: " + std::to_string(cuda().maxThreads) + ")");
    void* fn = cuFunction(I, k.src, k.cname);
    // parametry: wskaźniki urządzenia i skalary w typach z adnotacji
    struct Slot { CUdptr p; int32_t i32; int64_t i64; float f32; double f64; unsigned char b; };
    std::vector<Slot> slots(a.pos.size());
    std::vector<void*> params;
    for (size_t i = 0; i < a.pos.size(); i++) {
        const KType& kt = k.params[i];
        const Value& v = a.pos[i];
        Slot& s = slots[i];
        std::string pn = nameOf(d->params[i].name);
        if (kt.t == CT::Buf) {
            if (!isTensor(v)) I.raise("TypeError", "kernel '" + d->name + "': argument '" + pn + "' musi być tensorem na GPU");
            TV t = tv(I, v);
            if (t.dt != kt.elem) I.raise("TypeError", "kernel '" + d->name + "': argument '" + pn + "' ma typ " + dname(t.dt) + ", oczekiwano buffer<" + dname(kt.elem) + ">");
            s.p = t.dev->ptr;
            params.push_back(&s.p);
            continue;
        }
        if (!v.isNum() && !v.isBool()) I.raise("TypeError", "kernel '" + d->name + "': argument '" + pn + "' musi być liczbą");
        double x = v.isBool() ? (double)v.b : v.num();
        switch (kt.t) {
            case CT::I32: s.i32 = (int32_t)(v.isInt() ? v.i : (int64_t)x); params.push_back(&s.i32); break;
            case CT::I64: s.i64 = v.isInt() ? v.i : (int64_t)x; params.push_back(&s.i64); break;
            case CT::F32: s.f32 = (float)x; params.push_back(&s.f32); break;
            case CT::F64: s.f64 = x; params.push_back(&s.f64); break;
            default: s.b = x != 0; params.push_back(&s.b); break;
        }
    }
    Cuda& C = cuda();
    C.CtxSetCurrent(C.ctx);
    cuCheck(I, C.LaunchKernel(fn, (unsigned)grid.x, (unsigned)grid.y, (unsigned)grid.z, (unsigned)block.x, (unsigned)block.y, (unsigned)block.z, 0, C.stream,
                              params.data(), nullptr),
            "cuLaunchKernel");
    // zadanie kończy się, gdy strumień zakończy pracę (CPU w tym czasie działa dalej)
    Interp* ip = &I;
    return schedSpawn(I, [ip]() -> Value {
        Cuda& C2 = cuda();
        auto now = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
        schedWait(*ip, [&C2] { return C2.StreamQuery(C2.stream) != 600; }, now() + 0.0002);
        CUres r = C2.StreamQuery(C2.stream);
        if (r) ip->raise("RuntimeError", "błąd wykonania kernela: " + cuErr(C2, r));
        return Value();
    }, task->name);
}

Value cudaLaunch(Interp& I, Value, Args& a) {
    if (a.pos.size() != 1) I.raise("TypeError", "cuda.launch(kernel, grid = ..., block = ...)");
    const Value* g = a.getKw(intern("grid"));
    const Value* b = a.getKw(intern("block"));
    if (!g || !b) I.raise("TypeError", "cuda.launch: podaj grid = ... i block = ...");
    kernelFn(I, a.pos[0]);
    auto l = std::make_shared<BuiltinObj>("cuda.launch", [](Interp& I2, Value s, Args& b2) -> Value {
        auto* t = as<TupleObj>(s);
        return doLaunch(I2, t->items[0], dim3Of(I2, t->items[1], "grid"), dim3Of(I2, t->items[2], "block"), b2);
    });
    l->data = mkTuple({a.pos[0], *g, *b});
    return Value::obj(l);
}

Value cudaSynchronize(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "synchronize"); if (realGpu()) cuCheck(I, cuda().CtxSynchronize(), "synchronize"); return Value(); }
Value cudaDeviceCount(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "device_count"); return Value::integer(cuda().ok ? cuda().devCount : 0); }
Value cudaAvailable(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "available"); return Value::boolean(cuda().ok); }
Value cudaEmulate(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "emulate");
    if (!a.pos.empty()) g_emulate = I.truthy(a.pos[0]) || !cuda().ok;
    return Value::boolean(g_emulate || !cuda().ok);
}
Value cudaInfo(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 0, "info");
    Cuda& C = cuda();
    auto d = std::make_shared<DictObj>();
    d->set(mkStr("available"), Value::boolean(C.ok));
    d->set(mkStr("emulated"), Value::boolean(!realGpu()));
    if (C.ok) {
        d->set(mkStr("name"), mkStr(C.name));
        d->set(mkStr("compute"), mkStr(std::to_string(C.ccMajor) + "." + std::to_string(C.ccMinor)));
        d->set(mkStr("multiprocessors"), Value::integer(C.sms));
        d->set(mkStr("memory_mb"), Value::integer((int64_t)(C.mem >> 20)));
        d->set(mkStr("driver"), Value::integer(C.driverVersion));
        d->set(mkStr("nvrtc"), mkStr(C.nvrtcLib));
        d->set(mkStr("arch"), mkStr(C.arch));
    } else d->set(mkStr("reason"), mkStr(C.why));
    return Value::obj(d);
}
// with cuda.stream() as s { ... }: operacje w bloku trafiają do strumienia; wyjście z bloku czeka na ich koniec
Value streamEnter(Interp&, Value self, Args&) { return self; }
Value streamExit(Interp& I, Value, Args&) { if (realGpu()) cuCheck(I, cuda().StreamSynchronize(cuda().stream), "strumień"); return Value::boolean(false); }
Value streamSync(Interp& I, Value, Args&) { if (realGpu()) cuCheck(I, cuda().StreamSynchronize(cuda().stream), "strumień"); return Value(); }
Value cudaStream(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "stream"); return newInst(I, g_streamCls); }

// ---- zapytania na tensorach (spec 14.7): where / select / agregaty na danych tensora
Value tensorQuerySource(Interp& I, const Value& t) {
    TV x = tv(I, t);
    std::string d = hostData(I, x);
    auto l = mkList();
    for (size_t i = 0; i < x.n; i++) as<ListObj>(l)->items.push_back(elemValue(x.dt, d.data(), i));
    return l;
}

void ensureClasses(Interp& I) {
    if (g_tensorCls) return;
    g_tensorCls = nativeClass(I, "Tensor", nullptr,
                              {{"to", mTo}, {"cpu", mCpu}, {"gpu", mGpu}, {"to_list", mToList}, {"tolist", mToList}, {"item", mItem}, {"to_matrix", mToMatrix},
                               {"astype", mAsType}, {"reshape", mReshape}, {"release", mRelease}, {"sum", mSum}, {"min", mMin}, {"max", mMax},
                               {"mean", mMean}, {"average", mMean}, {"ndim", mNdim}, {"numel", mSize}, {"__getitem__", mGetItem}, {"__setitem__", mSetItem},
                               {"__len__", mLen}, {"__iter__", mIter}, {"__repr__", mRepr}, {"__str__", mRepr}, {"__add__", mAdd}, {"__radd__", mAdd},
                               {"__sub__", mSub}, {"__rsub__", mRSub}, {"__mul__", mMul}, {"__rmul__", mMul}, {"__truediv__", mDiv},
                               {"__rtruediv__", mRDiv}, {"__neg__", mNeg}, {"__matmul__", mMatmul},
                               {"transpose", [](Interp& I2, Value s, Args&) { return mTranspose(I2, s); }},
});
    // właściwości tylko do odczytu: A.T, A.size
    auto prop = [&](const char* n, NativeFn f) {
        auto p = std::make_shared<PropertyObj>();
        p->getter = mkBuiltin(n, f);
        g_tensorCls->attrs[intern(n)] = Value::obj(p);
    };
    prop("T", [](Interp& I2, Value s, Args&) { return mTranspose(I2, s); });
    prop("size", [](Interp& I2, Value s, Args&) { return Value::integer((int64_t)tv(I2, s).n); });
    g_kernelCls = nativeClass(I, "Kernel", nullptr, {{"__call__", kernelCall}, {"source", kernelSource}, {"__repr__", kernelRepr}});
    g_streamCls = nativeClass(I, "Stream", nullptr, {{"__enter__", streamEnter}, {"__exit__", streamExit}, {"synchronize", streamSync}});
}

} // namespace

bool gpuIsTensor(const Value& v) { return isTensor(v); }
Value gpuTensorElements(Interp& I, const Value& t) { return tensorQuerySource(I, t); }
Value gpuTensorFrom(Interp& I, const Value& src, bool toGpu) { ensureClasses(I); return fromValue(I, src, nullptr, toGpu); }

void installGpu(Interp& I, const EnvRef& builtins) {
    ensureClasses(I);
    if (const char* g = std::getenv("AXIOM_GPU")) { std::string s = g; if (s == "emulate" || s == "cpu") g_emulate = true; }
    auto def = [&](const char* n, Value v) { builtins->define(intern(n), v); };
    auto tb = [](const char* n, NativeFn f) {   // funkcje tensor.* przyjmują <T> (patrz Interp::specialize)
        auto b = std::make_shared<BuiltinObj>(std::string("tensor.") + n, f);
        b->data = mkStr("");
        return Value::obj(b);
    };
    def("tensor", module("tensor", {{"zeros", tb("zeros", tZeros)}, {"ones", tb("ones", tOnes)}, {"empty", tb("empty", tEmpty)},
                                    {"full", tb("full", tFull)}, {"rand", tb("rand", tRand)}, {"from_list", tb("from_list", tFromList)},
                                    {"arange", tb("arange", tArange)}, {"linspace", tb("linspace", tLinspace)}, {"seed", fn("seed", tSeed)},
                                    {"Tensor", Value::obj(nat::refOf(I, g_tensorCls))}}));
    auto gb = [](const char* n, NativeFn f, const char* data = "") {
        auto b = std::make_shared<BuiltinObj>(std::string("gpu.") + n, f);
        b->data = mkStr(data);
        return Value::obj(b);
    };
    g_gpuModule = module("gpu", {{"global_id", gb("global_id", gGlobalId)}, {"local_id", gb("local_id", gLocalId)}, {"thread_id", gb("thread_id", gLocalId)},
                                 {"block_id", gb("block_id", gBlockId)}, {"block_dim", gb("block_dim", gBlockDim)}, {"grid_dim", gb("grid_dim", gGridDim)},
                                 {"sync_threads", gb("sync_threads", gSync)}, {"shared", gb("shared", gShared)},
                                 {"atomic_add", gb("atomic_add", gAtomic, "add")}, {"atomic_max", gb("atomic_max", gAtomic, "max")},
                                 {"atomic_min", gb("atomic_min", gAtomic, "min")}});
    def("gpu", g_gpuModule);
    Value cu = module("cuda", {{"launch", fn("launch", cudaLaunch)}, {"synchronize", fn("synchronize", cudaSynchronize)},
                               {"device_count", fn("device_count", cudaDeviceCount)}, {"available", fn("available", cudaAvailable)},
                               {"emulate", fn("emulate", cudaEmulate)}, {"info", fn("info", cudaInfo)}, {"stream", fn("stream", cudaStream)},
                               {"__call__", fn("cuda", cudaDecorate)}});
    def("cuda", cu);
}

} // namespace ax
