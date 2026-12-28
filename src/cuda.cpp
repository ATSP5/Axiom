// Axiom — uruchamianie kerneli @cuda na kartach NVIDIA.
// Sterownik (nvcuda / libcuda) i kompilator NVRTC są ładowane dopiero przy pierwszym użyciu, więc interpreter
// buduje się i działa bez CUDA. Kernel: AST -> CUDA C++ (jit.cpp) -> NVRTC -> cubin w .axcache -> sterownik.
// Funkcja @cuda nigdy nie liczy się na CPU: brak karty, sterownika albo NVRTC to CudaError.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "cuda.h"
#include "native.h"
#include "tools.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <list>
#include <map>
#include <memory>

namespace ax {

namespace fs = std::filesystem;
using namespace nat;

namespace {

// ======================================================================= CUDA Driver API i NVRTC (z nagłówków cuda.h / nvrtc.h)
using CUresult = int;
using CUdevice = int;
using CUdeviceptr = unsigned long long;
using CUcontext = struct CUctx_st*;
using CUmodule = struct CUmod_st*;
using CUfunction = struct CUfunc_st*;
using CUstream = struct CUstream_st*;
using CUevent = struct CUevent_st*;
using nvrtcProgram = struct _nvrtcProgram*;
constexpr CUresult kNotReady = 600, kOutOfMemory = 2;

#ifdef _WIN32
#define AX_CU __stdcall
#else
#define AX_CU
#endif

#define AX_CU_API(X) \
    X(Init, "cuInit", (unsigned)) \
    X(CtxCreate, "cuCtxCreate_v2", (CUcontext*, unsigned, CUdevice)) \
    X(DeviceGet, "cuDeviceGet", (CUdevice*, int)) \
    X(DeviceGetCount, "cuDeviceGetCount", (int*)) \
    X(DeviceGetName, "cuDeviceGetName", (char*, int, CUdevice)) \
    X(DeviceGetAttribute, "cuDeviceGetAttribute", (int*, int, CUdevice)) \
    X(PrimaryCtxRetain, "cuDevicePrimaryCtxRetain", (CUcontext*, CUdevice)) \
    X(CtxSetCurrent, "cuCtxSetCurrent", (CUcontext)) \
    X(MemAlloc, "cuMemAlloc_v2", (CUdeviceptr*, size_t)) \
    X(MemFree, "cuMemFree_v2", (CUdeviceptr)) \
    X(MemAllocHost, "cuMemAllocHost_v2", (void**, size_t)) \
    X(MemGetInfo, "cuMemGetInfo_v2", (size_t*, size_t*)) \
    X(MemcpyHtoDAsync, "cuMemcpyHtoDAsync_v2", (CUdeviceptr, const void*, size_t, CUstream)) \
    X(MemcpyPeerAsync, "cuMemcpyPeerAsync", (CUdeviceptr, CUcontext, CUdeviceptr, CUcontext, size_t, CUstream)) \
    X(MemcpyDtoHAsync, "cuMemcpyDtoHAsync_v2", (void*, CUdeviceptr, size_t, CUstream)) \
    X(MemsetD8Async, "cuMemsetD8Async", (CUdeviceptr, unsigned char, size_t, CUstream)) \
    X(ModuleLoadData, "cuModuleLoadData", (CUmodule*, const void*)) \
    X(ModuleUnload, "cuModuleUnload", (CUmodule)) \
    X(ModuleGetFunction, "cuModuleGetFunction", (CUfunction*, CUmodule, const char*)) \
    X(FuncGetAttribute, "cuFuncGetAttribute", (int*, int, CUfunction)) \
    X(LaunchKernel, "cuLaunchKernel", (CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, CUstream, void**, void**)) \
    X(StreamCreate, "cuStreamCreate", (CUstream*, unsigned)) \
    X(StreamDestroy, "cuStreamDestroy_v2", (CUstream)) \
    X(StreamSynchronize, "cuStreamSynchronize", (CUstream)) \
    X(StreamWaitEvent, "cuStreamWaitEvent", (CUstream, CUevent, unsigned)) \
    X(EventCreate, "cuEventCreate", (CUevent*, unsigned)) \
    X(EventRecord, "cuEventRecord", (CUevent, CUstream)) \
    X(EventQuery, "cuEventQuery", (CUevent)) \
    X(EventSynchronize, "cuEventSynchronize", (CUevent)) \
    X(GetErrorName, "cuGetErrorName", (CUresult, const char**)) \
    X(GetErrorString, "cuGetErrorString", (CUresult, const char**))

struct ErrDev { int kind, pad; int64_t a, b, tid[3]; char msg[208]; };   // jak AxErrDev w kernelu (jit.cpp)

// Strumień: operacje jednego strumienia wykonują się po kolei, a różnych — niezależnie od siebie.
struct Strm {
    CUstream h = nullptr;
    int dev = 0;
    ~Strm();
};
using StrmRef = std::shared_ptr<Strm>;

struct Dev {
    int idx = 0, arch = 0;            // arch: np. 120 dla sm_120
    CUdevice dev = 0;
    CUcontext ctx = nullptr;
    StrmRef main, cur;                // domyślny i bieżący (with strumien { ... })
    CUstream copy = nullptr;          // kopiowanie między CPU a kartą
    std::vector<std::pair<ErrDev*, CUevent>> errs;       // wolne bufory błędów i zdarzenia
    std::map<size_t, std::vector<CUdeviceptr>> cache;    // zwolniona pamięć do ponownego użycia
    size_t cached = 0;
};

struct Cu {
#define X(n, sym, args) CUresult(AX_CU* n) args = nullptr;
    AX_CU_API(X)
#undef X
    bool ok = false;
    std::string why;                  // dlaczego CUDA jest niedostępna
    int devices = 0, real = 0;        // liczba kart; real: bez kart wirtualnych
    int cur = 0;                      // karta domyślna (cuda.set_device)
    std::vector<std::unique_ptr<Dev>> devs;      // otwierane przy pierwszym użyciu
};

#define AX_RTC_API(X) \
    X(Version, "nvrtcVersion", (int*, int*)) \
    X(GetNumSupportedArchs, "nvrtcGetNumSupportedArchs", (int*)) \
    X(GetSupportedArchs, "nvrtcGetSupportedArchs", (int*)) \
    X(CreateProgram, "nvrtcCreateProgram", (nvrtcProgram*, const char*, const char*, int, const char* const*, const char* const*)) \
    X(DestroyProgram, "nvrtcDestroyProgram", (nvrtcProgram*)) \
    X(CompileProgram, "nvrtcCompileProgram", (nvrtcProgram, int, const char* const*)) \
    X(GetPTXSize, "nvrtcGetPTXSize", (nvrtcProgram, size_t*)) \
    X(GetPTX, "nvrtcGetPTX", (nvrtcProgram, char*)) \
    X(GetCUBINSize, "nvrtcGetCUBINSize", (nvrtcProgram, size_t*)) \
    X(GetCUBIN, "nvrtcGetCUBIN", (nvrtcProgram, char*)) \
    X(GetProgramLogSize, "nvrtcGetProgramLogSize", (nvrtcProgram, size_t*)) \
    X(GetProgramLog, "nvrtcGetProgramLog", (nvrtcProgram, char*))

struct Rtc {
#define X(n, sym, args) int(*n) args = nullptr;
    AX_RTC_API(X)
#undef X
    bool ok = false;
    std::string why;
};

std::string cuMessage(Cu& c, CUresult r) {
    const char *n = nullptr, *s = nullptr;
    if (c.GetErrorName) c.GetErrorName(r, &n);
    if (c.GetErrorString) c.GetErrorString(r, &s);
    return (n ? std::string(n) : "CUDA_ERROR " + std::to_string(r)) + (s ? std::string(" (") + s + ")" : "");
}

// otwiera kartę: kontekst i strumienie
CUresult openDevice(Cu& c, int i) {
    auto d = std::make_unique<Dev>();
    d->idx = i;
    int major = 0, minor = 0;
    CUresult r = c.DeviceGet(&d->dev, i % c.real);
    if (!r) r = c.DeviceGetAttribute(&major, 75, d->dev);
    if (!r) r = c.DeviceGetAttribute(&minor, 76, d->dev);
    if (!r) r = i < c.real ? c.PrimaryCtxRetain(&d->ctx, d->dev) : c.CtxCreate(&d->ctx, 0, d->dev);
    if (!r) r = c.CtxSetCurrent(d->ctx);
    d->arch = major * 10 + minor;
    // flaga 1 (NON_BLOCKING): strumień nie czeka na inne przez wspólny strumień domyślny sterownika
    d->main = std::make_shared<Strm>();
    d->main->dev = i;
    if (!r) r = c.StreamCreate(&d->main->h, 1);
    if (!r) r = c.StreamCreate(&d->copy, 1);
    d->cur = d->main;
    if (!r) c.devs[(size_t)i] = std::move(d);
    return r;
}

Cu& driver() {
    static Cu c;
    static bool done = false;
    if (done) return c;
    done = true;
    if (const char* off = std::getenv("AXIOM_CUDA")) if (off[0] == '0') { c.why = "CUDA wyłączona (AXIOM_CUDA=0)"; return c; }
    void* lib = nullptr;
#ifdef _WIN32
    lib = loadNativeLibrary("nvcuda.dll");
#elif !defined(__APPLE__)
    for (const char* n : {"libcuda.so.1", "libcuda.so"}) if (!lib) lib = loadNativeLibrary(n);
#endif
    if (!lib) { c.why = "nie znaleziono sterownika NVIDIA"; return c; }
#define X(n, sym, args) \
    c.n = (decltype(c.n))nativeSymbol(lib, sym); \
    if (!c.n) { c.why = std::string("sterownik NVIDIA jest za stary (brak funkcji ") + sym + ")"; return c; }
    AX_CU_API(X)
#undef X
    auto bad = [&](CUresult r) { if (r) c.why = "nie można uruchomić CUDA: " + cuMessage(c, r); return r != 0; };
    if (bad(c.Init(0)) || bad(c.DeviceGetCount(&c.devices))) return c;
    if (c.devices == 0) { c.why = "nie znaleziono karty NVIDIA"; return c; }
    c.real = c.devices;
    // karty wirtualne: osobne konteksty na tych samych kartach — do sprawdzania kodu dla wielu kart na jednej
    if (const char* v = std::getenv("AXIOM_CUDA_VIRTUAL")) c.devices = std::clamp(std::atoi(v), c.devices, 16);
    c.devs.resize((size_t)c.devices);
    std::string why;
    if (CUresult r = openDevice(c, 0)) { c.why = "nie można otworzyć karty: " + cuMessage(c, r); return c; }
    c.ok = true;
    return c;
}

std::string u8(const fs::path& p) { auto s = p.u8string(); return std::string(s.begin(), s.end()); }

Rtc& nvrtc() {
    static Rtc r;
    static bool done = false;
    if (done) return r;
    done = true;
    std::vector<std::string> cands;
    auto scan = [&](const fs::path& dir) {
        std::error_code ec;
        std::vector<std::string> found;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string n = u8(it->path().filename());
#ifdef _WIN32
            if (n.rfind("nvrtc64_", 0) == 0 && n.size() > 4 && n.substr(n.size() - 4) == ".dll") found.push_back(u8(it->path()));
#else
            if (n.rfind("libnvrtc.so", 0) == 0) found.push_back(u8(it->path()));
#endif
        }
        std::sort(found.rbegin(), found.rend());      // najnowsza wersja pierwsza
        cands.insert(cands.end(), found.begin(), found.end());
    };
    for (const char* v : {"CUDA_PATH", "CUDA_HOME"}) if (const char* p = std::getenv(v)) for (const char* s : {"bin", "bin/x64", "lib64", "lib"}) scan(fs::u8path(p) / s);
#ifdef _WIN32
    if (const char* pf = std::getenv("ProgramFiles")) {
        std::error_code ec;
        std::vector<fs::path> vers;
        for (fs::directory_iterator it(fs::u8path(pf) / "NVIDIA GPU Computing Toolkit" / "CUDA", ec), end; !ec && it != end; it.increment(ec)) vers.push_back(it->path());
        std::sort(vers.rbegin(), vers.rend());
        for (auto& v : vers) { scan(v / "bin"); scan(v / "bin" / "x64"); }
    }
    for (const char* n : {"nvrtc64_130_0.dll", "nvrtc64_120_0.dll", "nvrtc64_112_0.dll"}) cands.push_back(n);
#else
    for (const char* d : {"/usr/local/cuda/lib64", "/opt/cuda/lib64", "/usr/lib/x86_64-linux-gnu"}) scan(d);
    for (const char* n : {"libnvrtc.so", "libnvrtc.so.13", "libnvrtc.so.12", "libnvrtc.so.11.2"}) cands.push_back(n);
#endif
    void* lib = nullptr;
    for (auto& n : cands) {
        if (!(lib = loadNativeLibrary(n))) continue;
#ifdef _WIN32
        // NVRTC szuka nvrtc-builtins tylko w PATH; biblioteka załadowana wcześniej pełną ścieżką zostanie znaleziona
        std::error_code ec;
        for (fs::directory_iterator it(fs::u8path(n).parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
            const std::string f = u8(it->path().filename());
            if (f.rfind("nvrtc-builtins64_", 0) == 0) loadNativeLibrary(u8(it->path()));
        }
#endif
        break;
    }
    if (!lib) { r.why = "nie znaleziono kompilatora NVRTC — zainstaluj CUDA Toolkit"; return r; }
#define X(n, sym, args) \
    r.n = (decltype(r.n))nativeSymbol(lib, sym); \
    if (!r.n) { r.why = std::string("biblioteka NVRTC jest za stara (brak funkcji ") + sym + ")"; return r; }
    AX_RTC_API(X)
#undef X
    r.ok = true;
    return r;
}

Cu& need(Interp& I) {
    Cu& c = driver();
    if (!c.ok) I.raise("CudaError", "CUDA jest niedostępna: " + c.why);
    return c;
}
// karta o numerze i, z jej kontekstem ustawionym jako bieżący
Dev& device(Interp& I, Cu& c, int i) {
    if (i < 0 || i >= c.devices) I.raise("CudaError", "nie ma karty gpu:" + std::to_string(i) + " (liczba kart: " + std::to_string(c.devices) + ")");
    if (!c.devs[(size_t)i]) {
        if (CUresult r = openDevice(c, i)) I.raise("CudaError", "nie można otworzyć karty gpu:" + std::to_string(i) + ": " + cuMessage(c, r));
    } else c.CtxSetCurrent(c.devs[(size_t)i]->ctx);
    return *c.devs[(size_t)i];
}
void unloadStream(Cu& c, Strm* s);
void check(Interp& I, Cu& c, CUresult r, const std::string& what) {
    if (r == kOutOfMemory) I.raise("CudaError", what + ": brak pamięci GPU");
    if (r) I.raise("CudaError", what + ": " + cuMessage(c, r));
}

// ======================================================================= bufory
size_t elemSize(GT t) { return t == GT::BufF64 || t == GT::BufI64 ? 8 : t == GT::BufU8 ? 1 : 4; }
const char* dtypeName(GT t) {
    switch (t) {
        case GT::BufF32: return "f32";
        case GT::BufF64: return "f64";
        case GT::BufI32: return "i32";
        case GT::BufI64: return "i64";
        default: return "u8";
    }
}
bool dtypeOf(const std::string& n, GT& t) {
    if (n == "f32") t = GT::BufF32;
    else if (n == "f64" || n == "float") t = GT::BufF64;
    else if (n == "i32") t = GT::BufI32;
    else if (n == "i64" || n == "int") t = GT::BufI64;
    else if (n == "u8") t = GT::BufU8;
    else return false;
    return true;
}

struct Launch;
using LaunchRef = std::shared_ptr<Launch>;

// Zwolniona pamięć wraca do puli karty: cuMemAlloc i cuMemFree są wolne, a tensory tworzą dużo buforów pośrednich.
constexpr size_t kCacheBlock = (size_t)256 << 20, kCacheTotal = (size_t)1 << 30;
size_t roundSize(size_t n) {
    if (n > ((size_t)1 << 20)) return (n + 0xFFFFF) & ~(size_t)0xFFFFF;
    size_t r = 512;
    while (r < n) r *= 2;
    return r;
}
void flushCache(Cu& c, Dev& d) {
    for (auto& kv : d.cache) for (CUdeviceptr p : kv.second) c.MemFree(p);
    d.cache.clear();
    d.cached = 0;
}

struct BufObj : InstanceObj {
    CUdeviceptr p = 0;
    int64_t n = 0;
    GT t = GT::BufF32;
    int dev = 0;
    size_t bytes = 0;                 // przydzielone (zaokrąglone)
    bool freed = false;
    LaunchRef lastWrite;              // ostatni kernel, który zapisuje bufor
    using InstanceObj::InstanceObj;
    ~BufObj() override { release(true); }
    void release(bool reuse) {        // uruchomione kernele trzymają referencje do swoich buforów, więc tu nikt już nie czyta
        if (p) {
            Cu& c = driver();
            Dev* d = c.ok ? c.devs[(size_t)dev].get() : nullptr;
            if (d && reuse && bytes <= kCacheBlock && d->cached + bytes <= kCacheTotal) { d->cache[bytes].push_back(p); d->cached += bytes; }
            else if (d) { c.CtxSetCurrent(d->ctx); c.MemFree(p); }
        }
        p = 0;
        freed = true;
    }
};
ClassObj* g_bufCls = nullptr;
Ref g_bufRef;

BufObj* asBuf(const Value& v) { return isKind(v, Kind::Instance) ? dynamic_cast<BufObj*>(as<InstanceObj>(v)) : nullptr; }
BufObj* bufArg(Interp& I, const Value& v) {
    BufObj* b = asBuf(v);
    if (!b) I.raise("TypeError", "oczekiwano obiektu buffer<T>, nie '" + I.typeName(v) + "'");
    if (b->freed) I.raise("ValueError", "bufor został zwolniony (free)");
    return b;
}

template <class T> T intElem(Interp& I, const Value& v, const char* name) {
    if (!v.isInt() && !v.isBool()) I.raise("TypeError", std::string("element buffer<") + name + "> musi być liczbą całkowitą, nie '" + I.typeName(v) + "'");
    const int64_t x = v.isInt() ? v.i : v.b;
    if (x < (int64_t)std::numeric_limits<T>::min() || x > (int64_t)std::numeric_limits<T>::max())
        I.raise("OverflowError", "wartość " + std::to_string(x) + " poza zakresem typu " + name);
    return (T)x;
}
void putElem(Interp& I, GT t, char* at, const Value& v) {
    auto num = [&]() -> double {
        if (!v.isNum() && !v.isBool()) I.raise("TypeError", std::string("element buffer<") + dtypeName(t) + "> musi być liczbą, nie '" + I.typeName(v) + "'");
        return v.isBool() ? v.b : v.num();
    };
    switch (t) {
        case GT::BufF32: { float x = (float)num(); std::memcpy(at, &x, 4); return; }
        case GT::BufF64: { double x = num(); std::memcpy(at, &x, 8); return; }
        case GT::BufI32: { int32_t x = intElem<int32_t>(I, v, "i32"); std::memcpy(at, &x, 4); return; }
        case GT::BufI64: { int64_t x = intElem<int64_t>(I, v, "i64"); std::memcpy(at, &x, 8); return; }
        default: { uint8_t x = intElem<uint8_t>(I, v, "u8"); std::memcpy(at, &x, 1); return; }
    }
}
Value getElem(GT t, const char* at) {
    switch (t) {
        case GT::BufF32: { float x; std::memcpy(&x, at, 4); return Value::flt(x); }
        case GT::BufF64: { double x; std::memcpy(&x, at, 8); return Value::flt(x); }
        case GT::BufI32: { int32_t x; std::memcpy(&x, at, 4); return Value::integer(x); }
        case GT::BufI64: { int64_t x; std::memcpy(&x, at, 8); return Value::integer(x); }
        default: return Value::integer((uint8_t)*at);
    }
}
std::string pack(Interp& I, GT t, const Value& src) {
    const size_t es = elemSize(t);
    if (isKind(src, Kind::Bytes)) {
        if (t != GT::BufU8) I.raise("TypeError", "bytes można skopiować tylko do buffer<u8>");
        return as<BytesObj>(src)->data;
    }
    if (isKind(src, Kind::Matrix)) {
        auto* m = as<MatrixObj>(src);
        if (!m->im.empty() || (t != GT::BufF32 && t != GT::BufF64)) I.raise("TypeError", "macierz (rzeczywistą) można skopiować do buffer<f32> albo buffer<f64>");
        std::string out(m->d.size() * es, '\0');
        for (size_t i = 0; i < m->d.size(); i++) putElem(I, t, &out[i * es], Value::flt(m->d[i]));
        return out;
    }
    std::vector<Value> items = isKind(src, Kind::List) ? as<ListObj>(src)->items : I.toVector(src);
    std::string out(items.size() * es, '\0');
    for (size_t i = 0; i < items.size(); i++) putElem(I, t, &out[i * es], items[i]);
    return out;
}

// ======================================================================= uruchomione kernele
struct Launch {
    std::string name;
    StrmRef st;
    ErrDev* err = nullptr;            // pamięć komputera dostępna dla karty: tu kernel zapisuje błąd
    CUevent ev = nullptr;
    std::vector<std::pair<Value, bool>> uses;     // bufory żyją do końca kernela; true: kernel do nich zapisuje
    std::vector<LaunchRef> deps;      // kernele, które wcześniej zapisały te bufory
    LaunchRef cause;                  // błąd, przez który wyniki są niepełne: własny albo wcześniejszego kernela
    Value task;                       // zadanie zwrócone przez cuda.launch (tylko do czasu zakończenia)
    bool done = false, delivered = false;
    CUresult rc = 0;
    int kind = 0;
    std::string msg;
    bool failed() const { return rc || kind; }
};
std::list<LaunchRef>& pending() { static auto* l = new std::list<LaunchRef>(); return *l; }     // celowo bez niszczenia przy wyjściu

const char* errorName(int kind) {
    static const char* n[] = {"RuntimeError", "ZeroDivisionError", "IndexError", "ValueError", "OverflowError", "TypeError", "RuntimeError", "AssertionError"};
    return kind > 0 && kind < 8 ? n[kind] : "RuntimeError";
}

unsigned& failures() { static unsigned n = 1; return n; }
bool poll(Cu& c, const LaunchRef& l) {
    if (l->done) return true;
    CUresult r = c.EventQuery(l->ev);
    if (r == kNotReady) return false;
    l->done = true;
    l->rc = r;
    l->uses.clear();
    if (!r && l->err->kind) {
        l->kind = l->err->kind;
        failures()++;
        const ErrDev& e = *l->err;
        std::string m(e.msg, strnlen(e.msg, sizeof e.msg));
        for (size_t p = 0, k = 0; (p = m.find('%', p)) != std::string::npos;) {
            if (m.compare(p, 4, "%lld") == 0) { std::string x = std::to_string((long long)(k++ ? e.b : e.a)); m.replace(p, 4, x); p += x.size(); }
            else if (m.compare(p, 2, "%%") == 0) { m.erase(p, 1); p++; }
            else p++;
        }
        std::string id = std::to_string((long long)e.tid[0]);
        if (e.tid[1] || e.tid[2]) id = "(" + id + ", " + std::to_string((long long)e.tid[1]) + ", " + std::to_string((long long)e.tid[2]) + ")";
        l->msg = m + " [kernel '" + l->name + "', wątek " + id + "]";
    }
    if (!r) c.devs[(size_t)l->st->dev]->errs.push_back({l->err, l->ev});
    l->err = nullptr;
    if (l->failed()) l->cause = l;
    for (auto& d : l->deps) {
        if (!d->done) { c.EventSynchronize(d->ev); poll(c, d); }      // skończył się wcześniej, ale zdarzenie innego strumienia bywa widoczne później
        if (!l->cause) l->cause = d->cause;
    }
    l->deps.clear();
    return true;
}
// Czy program już zobaczył błąd: przy odczycie danych albo przez await na zadaniu. Samo zakończenie zadania to za mało.
bool seen(const LaunchRef& l) {
    if (!l->delivered && isKind(l->task, Kind::Task) && as<TaskObj>(l->task)->observed) l->delivered = true;
    if (l->delivered) l->task = Value();
    return l->delivered;
}
[[noreturn]] void raiseError(Interp& I, Cu& c, const LaunchRef& l) {
    if (l->rc) I.raise("CudaError", "kernel '" + l->name + "': " + cuMessage(c, l->rc));
    I.raise(errorName(l->kind), l->msg);
}
void reap(Cu& c) {
    auto& q = pending();
    std::vector<Strm*> busy;          // w strumieniu kończą się po kolei: po pierwszym niegotowym nie ma co pytać o następne
    for (auto it = q.begin(); it != q.end();) {
        Strm* s = (*it)->st.get();
        if (!(*it)->done && std::find(busy.begin(), busy.end(), s) != busy.end()) { ++it; continue; }
        if (!poll(c, *it)) { busy.push_back(s); ++it; continue; }
        if ((*it)->failed() && !seen(*it)) { ++it; continue; }     // błąd czeka na odebranie
        if ((*it)->cause == *it) (*it)->cause = nullptr;           // bez cyklu referencji
        it = q.erase(it);
    }
}
[[noreturn]] void fail(Interp& I, Cu& c, LaunchRef l) {
    l->delivered = true;
    if (isKind(l->task, Kind::Task)) as<TaskObj>(l->task)->observed = true;      // błąd odebrany tutaj nie jest raportowany drugi raz
    l->task = Value();
    pending().remove(l);
    if (l->cause == l) l->cause = nullptr;
    raiseError(I, c, l);
}
// Czeka na wszystkie kernele (strumienia st albo całej karty dev, -1: wszystkich kart) i zgłasza ich nieodebrany błąd.
void finish(Interp& I, Cu& c, int dev = -1, Strm* st = nullptr) {
    auto mine = [&](const LaunchRef& l) { return (dev < 0 || l->st->dev == dev) && (!st || l->st.get() == st); };
    std::vector<LaunchRef> all;
    for (auto& l : pending()) if (mine(l)) all.push_back(l);
    for (auto& l : all) if (!l->done) c.EventSynchronize(l->ev);
    reap(c);
    for (auto& l : all) if (l->done && l->failed() && !seen(l)) fail(I, c, l);
}
// Przed odczytem: czeka na kernel, który ostatnio zapisał bufor. Błąd jego albo wcześniejszego kernela, z którego
// wyniku korzystał, jest zgłaszany tutaj (dane byłyby niepełne).
void waitWrite(Interp& I, Cu& c, BufObj* b) {
    LaunchRef l = b->lastWrite;
    if (!l) return;
    if (!l->done) { c.EventSynchronize(l->ev); reap(c); }
    b->lastWrite = nullptr;
    if (l->cause && l->cause->failed() && !seen(l->cause)) fail(I, c, l->cause);
}
// Przed zapisem i zwolnieniem: czeka na wszystkie kernele używające bufora.
void waitUses(Cu& c, BufObj* b) {
    std::vector<LaunchRef> all;
    for (auto& l : pending()) if (!l->done) for (auto& u : l->uses) if (u.first.o.get() == b) { all.push_back(l); break; }
    for (auto& l : all) c.EventSynchronize(l->ev);
    reap(c);
}

CUdeviceptr allocate(Interp& I, Cu& c, Dev& d, size_t bytes, const std::string& what) {
    reap(c);
    auto it = d.cache.find(bytes);
    if (it != d.cache.end() && !it->second.empty()) {
        CUdeviceptr p = it->second.back();
        it->second.pop_back();
        d.cached -= bytes;
        return p;
    }
    CUdeviceptr p = 0;
    CUresult r = c.MemAlloc(&p, bytes);
    if (r == kOutOfMemory) {          // pamięć mogą jeszcze trzymać pula i działające kernele
        for (auto& l : pending()) if (!l->done && l->st->dev == d.idx) c.EventSynchronize(l->ev);
        reap(c);
        flushCache(c, d);
        r = c.MemAlloc(&p, bytes);
    }
    check(I, c, r, what);
    return p;
}

Strm::~Strm() {
    Cu& c = driver();
    if (!h || !c.ok || !c.devs[(size_t)dev]) return;
    c.CtxSetCurrent(c.devs[(size_t)dev]->ctx);
    c.StreamSynchronize(h);
    unloadStream(c, this);
    c.StreamDestroy(h);
}

void copyIn(Interp& I, BufObj* b, int64_t off, const void* src, size_t n) {
    Cu& c = need(I);
    Dev& d = device(I, c, b->dev);
    if (!n) return;
    CUresult r = src ? c.MemcpyHtoDAsync(b->p + (CUdeviceptr)off, src, n, d.copy) : c.MemsetD8Async(b->p + (CUdeviceptr)off, 0, n, d.copy);
    const CUresult r2 = c.StreamSynchronize(d.copy);
    check(I, c, r ? r : r2, "zapis bufora");
}
void copyOut(Interp& I, BufObj* b, int64_t off, void* dst, size_t n) {
    Cu& c = need(I);
    waitWrite(I, c, b);
    Dev& d = device(I, c, b->dev);
    if (!n) return;
    CUresult r = c.MemcpyDtoHAsync(dst, b->p + (CUdeviceptr)off, n, d.copy);
    const CUresult r2 = c.StreamSynchronize(d.copy);
    check(I, c, r ? r : r2, "odczyt bufora");
}

std::string readBack(Interp& I, BufObj* b, int64_t from, int64_t n) {
    const size_t es = elemSize(b->t);
    std::string out((size_t)n * es, '\0');
    copyOut(I, b, from * (int64_t)es, &out[0], out.size());
    return out;
}

// karta z argumentu device = ...: brak / gpu — karta domyślna, liczba albo "gpu:1" — wybrana; -1 to CPU
int deviceArg(Interp& I, const Value& v) {
    auto cur = [&] { return need(I).cur; };
    if (v.isNone()) return cur();
    if (v.isInt()) { need(I); device(I, driver(), (int)std::clamp<int64_t>(v.i, -1, 1 << 20)); return (int)v.i; }
    if (isKind(v, Kind::Module) && as<ModuleObj>(v)->name == "gpu") return cur();
    if (isKind(v, Kind::Str)) {
        const std::string& s = as<StrObj>(v)->s;
        if (s == "cpu") return -1;
        if (s == "gpu" || s == "cuda") return cur();
        const size_t k = s.find(':');
        if (k != std::string::npos && (s.substr(0, k) == "gpu" || s.substr(0, k) == "cuda") && k + 1 < s.size() && s.size() - k < 6 &&
            s.find_first_not_of("0123456789", k + 1) == std::string::npos) {
            const int i = std::stoi(s.substr(k + 1));
            device(I, need(I), i);
            return i;
        }
    }
    I.raise("ValueError", "nieznane urządzenie " + I.repr(v) + " (cpu, gpu, numer karty albo \"gpu:1\")");
}
int cardArg(Interp& I, const Value& v, const char* what) {
    const int d = deviceArg(I, v);
    if (d < 0) I.raise("ValueError", std::string(what) + ": bufor i kernel działają tylko na karcie, nie na CPU");
    return d;
}

Value bToList(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "to_list");
    BufObj* b = bufArg(I, self);
    std::string d = readBack(I, b, 0, b->n);
    std::vector<Value> out;
    out.reserve((size_t)b->n);
    for (int64_t i = 0; i < b->n; i++) out.push_back(getElem(b->t, d.data() + (size_t)i * elemSize(b->t)));
    return mkList(out);
}
Value bToMatrix(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "to_matrix");
    BufObj* b = bufArg(I, self);
    const int64_t r = argInt(I, a, 0, "to_matrix"), k = argInt(I, a, 1, "to_matrix");
    if (r < 0 || k < 0 || (k && r > b->n / k) || r * k != b->n) I.raise("ValueError", "to_matrix(): bufor ma " + std::to_string(b->n) + " elementów");
    std::string d = readBack(I, b, 0, b->n);
    Value m = mkMatrix(r, k, 0);
    for (int64_t i = 0; i < b->n; i++) as<MatrixObj>(m)->d[(size_t)i] = getElem(b->t, d.data() + (size_t)i * elemSize(b->t)).num();
    return m;
}
Value bWrite(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "write");
    BufObj* b = bufArg(I, self);
    std::string d = pack(I, b->t, a.pos[0]);
    if ((int64_t)(d.size() / elemSize(b->t)) != b->n)
        I.raise("ValueError", "write(): bufor ma " + std::to_string(b->n) + " elementów, podano " + std::to_string(d.size() / elemSize(b->t)));
    Cu& c = need(I);
    waitWrite(I, c, b);
    waitUses(c, b);
    copyIn(I, b, 0, d.data(), d.size());
    return Value();
}
Value bFree(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "free");
    BufObj* b = asBuf(self);
    if (b && !b->freed) { waitUses(need(I), b); b->release(false); }
    return Value();
}
Value bLen(Interp& I, Value self, Args&) { return Value::integer(bufArg(I, self)->n); }
Value bGet(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "indeks bufora");
    BufObj* b = bufArg(I, self);
    int64_t i = argInt(I, a, 0, "indeks bufora");
    if (i < 0) i += b->n;
    if (i < 0 || i >= b->n) I.raise("IndexError", "indeks bufora poza zakresem");
    return getElem(b->t, readBack(I, b, i, 1).data());
}
Value bRepr(Interp&, Value self, Args&) {
    BufObj* b = asBuf(self);
    if (!b) return mkStr("buffer");
    return mkStr(std::string("buffer<") + dtypeName(b->t) + ">(" + (b->freed ? std::string("zwolniony") : std::to_string(b->n)) + ")");
}

Value allocBuffer(Interp& I, int dev, GT t, int64_t n, bool zero) {
    if (n < 0) I.raise("ValueError", "rozmiar bufora nie może być ujemny");
    if (n > (int64_t)1 << 40) I.raise("ValueError", "rozmiar bufora jest za duży");
    Cu& c = need(I);
    Dev& d = device(I, c, dev);
    auto b = makeObj<BufObj>(g_bufCls, g_bufRef);
    Value v = Value::obj(b);
    b->t = t;
    b->n = n;
    b->dev = dev;
    if (n) {
        const size_t bytes = roundSize((size_t)n * elemSize(t));
        b->p = allocate(I, c, d, bytes, "buffer<" + std::string(dtypeName(t)) + ">(" + std::to_string(n) + ")");
        b->bytes = bytes;
        if (zero) copyIn(I, b.get(), 0, nullptr, (size_t)n * elemSize(t));
    }
    b->setField(intern("dtype"), mkStr(dtypeName(t)));
    b->setField(intern("size"), Value::integer(n));
    b->setField(intern("device"), Value::integer(dev));
    return v;
}
Value newBuffer(Interp& I, GT t, const Value& src, const Value& devSpec) {
    const int dev = cardArg(I, devSpec, "buffer");
    if (src.isInt()) return allocBuffer(I, dev, t, src.i, true);
    const std::string data = pack(I, t, src);
    Value v = allocBuffer(I, dev, t, (int64_t)(data.size() / elemSize(t)), false);
    copyIn(I, asBuf(v), 0, data.data(), data.size());
    return v;
}
// kopia na innej karcie (bezpośrednio między kartami); na tej samej: ten sam bufor
Value bTo(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "to");
    BufObj* b = bufArg(I, self);
    const int dev = cardArg(I, a.pos[0], "to");
    if (dev == b->dev) return self;
    Cu& c = need(I);
    waitWrite(I, c, b);
    Value out = allocBuffer(I, dev, b->t, b->n, false);
    if (!b->n) return out;
    BufObj* o = asBuf(out);
    const size_t bytes = (size_t)b->n * elemSize(b->t);
    Dev& dst = device(I, c, dev);
    Dev& src = device(I, c, b->dev);
    CUresult r = c.MemcpyPeerAsync(o->p, dst.ctx, b->p, src.ctx, bytes, src.copy);
    const CUresult r2 = c.StreamSynchronize(src.copy);
    if (r || r2) {                    // karty bez połączenia: przez pamięć komputera
        const std::string d = readBack(I, b, 0, b->n);
        copyIn(I, o, 0, d.data(), d.size());
    }
    return out;
}
void bufferArgs(Interp& I, Args& a, Value& dev) {
    for (auto& kv : a.kw) {
        if (nameOf(kv.first) != "device") I.raise("TypeError", "buffer: nieznany argument '" + nameOf(kv.first) + "' (device)");
        dev = kv.second;
    }
    a.kw.clear();
    argCount(I, a, 1, 1, "buffer");
}
// buffer(lista) bez typu: int -> i64, float -> f64
Value bufferCtor(Interp& I, Value, Args& a) {
    Value dev;
    bufferArgs(I, a, dev);
    if (a.pos[0].isInt()) I.raise("TypeError", "buffer(n): podaj typ elementów, np. buffer<f32>(n)");
    GT t = GT::BufF64;
    if (isKind(a.pos[0], Kind::Bytes)) t = GT::BufU8;
    else if (isKind(a.pos[0], Kind::List)) {
        auto& it = as<ListObj>(a.pos[0])->items;
        if (!it.empty() && std::all_of(it.begin(), it.end(), [](const Value& v) { return v.isInt(); })) t = GT::BufI64;
    }
    return newBuffer(I, t, a.pos[0], dev);
}

// ======================================================================= kernele
// Kod kernela załadowany osobno dla każdego strumienia: zmienne modułu do zgłaszania błędów nie są dzielone między strumienie.
struct Loaded { CUmodule m = nullptr; CUfunction fn = nullptr; int maxThreads = 0; };
struct Code {
    std::string name, src;
    bool fast = false;
    std::map<Strm*, Loaded> on;
};
struct Kernel {
    FunctionObj* f = nullptr;
    Value keep;
    bool device = false, checked = true;
    bool ready = false;               // przetłumaczony
    CudaUnit unit;
    Code code;
};
std::map<std::string, Code>& tensorCode() { static auto* m = new std::map<std::string, Code>(); return *m; }
std::vector<std::unique_ptr<Kernel>>& kernels() { static auto* k = new std::vector<std::unique_ptr<Kernel>>(); return *k; }

void unloadStream(Cu& c, Strm* s) {
    auto drop1 = [&](Code& k) { auto it = k.on.find(s); if (it != k.on.end()) { c.ModuleUnload(it->second.m); k.on.erase(it); } };
    for (auto& k : kernels()) drop1(k->code);
    for (auto& kv : tensorCode()) drop1(kv.second);
}

Value hostCall(Interp& I, Value self, Args&) {
    Kernel& k = *kernels()[(size_t)self.i];
    const std::string& n = k.f->decl->name;
    if (k.device) I.raise("TypeError", "funkcja @device '" + n + "' działa tylko wewnątrz kernela @cuda");
    I.raise("TypeError", "kernel @cuda '" + n + "' uruchamia się przez: await cuda.launch(" + n + ", grid = ..., block = ...)(argumenty)");
}
struct StreamObj : InstanceObj {
    StrmRef st;
    std::vector<StrmRef> outer;       // strumienie sprzed `with`
    using InstanceObj::InstanceObj;
};
ClassObj* g_streamCls = nullptr;
Ref g_streamRef;
StreamObj* asStream(const Value& v) { return isKind(v, Kind::Instance) ? dynamic_cast<StreamObj*>(as<InstanceObj>(v)) : nullptr; }

std::string gtName(GT t) {
    if (t < GT::Ten0) return std::string("buffer<") + dtypeName(t) + ">";
    const int k = (int)t - (int)GT::Ten0;
    static const char* el[] = {"f32", "f64", "i32", "i64", "u8", "bool"};
    std::string s = std::string("tensor<") + el[k / 4];
    for (int i = 0; i <= k % 4; i++) s += ", ?";
    return s + ">";
}

Kernel* kernelOf(const Value& v) {
    if (!isKind(v, Kind::Builtin)) return nullptr;
    auto* b = as<BuiltinObj>(v);
    return b->fn == hostCall && b->data.isInt() ? kernels()[(size_t)b->data.i].get() : nullptr;
}

Value makeKernel(Interp& I, const Value& fn, bool device, bool checked, bool fast) {
    const std::string dn = device ? "@device" : "@cuda";
    if (!isKind(fn, Kind::Function)) I.raise("TypeError", dn + " można zastosować tylko do funkcji (bez @jit i innych dekoratorów)");
    auto* f = as<FunctionObj>(fn);
    if (f->decl->isMethod || f->decl->isAsync || f->decl->hasYield || f->decl->noBody || !f->decl->typeParams.empty())
        I.raise("TypeError", dn + ": metody, funkcje async, generatory i funkcje generyczne nie mogą działać na GPU");
    auto k = std::make_unique<Kernel>();
    k->f = f;
    k->keep = fn;
    k->device = device;
    k->checked = checked;
    k->code.name = f->decl->name;
    k->code.fast = fast;
    kernels().push_back(std::move(k));
    auto b = makeObj<BuiltinObj>(f->decl->name, hostCall);
    b->data = Value::integer((int64_t)kernels().size() - 1);
    return Value::obj(b);
}
Value decorator(Interp& I, bool device, Args& a) {
    const std::string dn = device ? "@device" : "@cuda";
    if (a.pos.size() == 1 && a.kw.empty()) return makeKernel(I, a.pos[0], device, true, false);
    bool checked = true, fast = false;
    if (!a.pos.empty() || device) I.raise("TypeError", dn + ": opcje podaje się przez nazwę, np. @cuda(check = false)");
    for (auto& kv : a.kw) {
        const std::string& k = nameOf(kv.first);
        if (k == "check") checked = I.truthy(kv.second);
        else if (k == "fast") fast = I.truthy(kv.second);
        else I.raise("TypeError", dn + ": nieznana opcja '" + k + "' (check, fast)");
    }
    auto b = makeObj<BuiltinObj>("cuda", [](Interp& I2, Value s, Args& b2) -> Value {
        argCount(I2, b2, 1, 1, "dekorator");
        auto* t = as<TupleObj>(s);
        return makeKernel(I2, b2.pos[0], false, t->items[0].b, t->items[1].b);
    });
    b->data = mkTuple({Value::boolean(checked), Value::boolean(fast)});
    return Value::obj(b);
}
Value cudaDecorator(Interp& I, Value, Args& a) { return decorator(I, false, a); }
Value deviceDecorator(Interp& I, Value, Args& a) { return decorator(I, true, a); }

void translate(Interp& I, Kernel& k) {
    std::string why;
    CudaUnit u;
    if (!cudaTranslate(I, k.f, k.checked, u, why)) I.raise("CudaError", "funkcja '" + k.f->decl->name + "' nie może działać na GPU: " + why);
    k.unit = std::move(u);
}

std::string hashName(const std::string& s) {
    uint64_t h1 = 1469598103934665603ull, h2 = 0x9E3779B97F4A7C15ull;
    for (unsigned char c : s) { h1 = (h1 ^ c) * 1099511628211ull; h2 = (h2 + c) * 0xff51afd7ed558ccdull; h2 ^= h2 >> 29; }
    char b[40];
    std::snprintf(b, sizeof b, "%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
    return b;
}

std::string compile(Interp& I, int cardArch, const Code& k) {
    const std::string opts = "sm_" + std::to_string(cardArch) + (k.fast ? "|fast" : "|fmad=false");
    const std::string file = "axcuda_" + hashName(k.src + "|" + opts) + ".cubin";
    const fs::path path = fs::u8path(jitCacheDir(I)) / fs::u8path(file);
    std::string blob;
    if (embeddedNative(file, blob) && !blob.empty()) return blob;
    if (readAllFile(u8(path), blob) && !blob.empty()) return blob;
    Rtc& r = nvrtc();
    if (!r.ok) I.raise("CudaError", "nie można skompilować kernela '" + k.name + "': " + r.why);
    // cubin działa także ze sterownikiem starszym niż Toolkit; PTX tylko dla karty nowszej niż znana NVRTC
    int cnt = 0, best = 0;
    bool known = false;
    r.GetNumSupportedArchs(&cnt);
    std::vector<int> archs((size_t)std::max(cnt, 1));
    r.GetSupportedArchs(archs.data());
    for (int i = 0; i < cnt; i++) { known = known || archs[(size_t)i] == cardArch; if (archs[(size_t)i] <= cardArch) best = std::max(best, archs[(size_t)i]); }
    if (!known && !best) I.raise("CudaError", "ten CUDA Toolkit nie obsługuje karty o architekturze sm_" + std::to_string(cardArch) + " — zainstaluj starszą wersję");
    const std::string arch = known ? "-arch=sm_" + std::to_string(cardArch) : "-arch=compute_" + std::to_string(best);
    std::vector<const char*> o{arch.c_str(), "-std=c++17", "-w"};
    o.push_back(k.fast ? "-use_fast_math" : "-fmad=false");      // bez FMA: + - * / dają te same bity co na CPU
    nvrtcProgram p = nullptr;
    if (int e = r.CreateProgram(&p, k.src.c_str(), "axiom_kernel.cu", 0, nullptr, nullptr)) I.raise("CudaError", "NVRTC: błąd " + std::to_string(e));
    const int rc = r.CompileProgram(p, (int)o.size(), o.data());
    if (rc) {
        size_t n = 0;
        r.GetProgramLogSize(p, &n);
        std::string log(n + 1, '\0');
        r.GetProgramLog(p, &log[0]);
        log.resize(std::strlen(log.c_str()));
        if (log.size() > 1200) log.resize(1200);
        r.DestroyProgram(&p);
        I.raise("CudaError", "kompilacja kernela '" + k.name + "' nie powiodła się (NVRTC, kod " + std::to_string(rc) + "):\n" + log);
    }
    size_t n = 0;
    int g = known ? r.GetCUBINSize(p, &n) : r.GetPTXSize(p, &n);
    blob.assign(n, '\0');
    if (!g) g = known ? r.GetCUBIN(p, &blob[0]) : r.GetPTX(p, &blob[0]);
    r.DestroyProgram(&p);
    if (g || blob.empty()) I.raise("CudaError", "NVRTC nie zwrócił kodu kernela (kod " + std::to_string(g) + ")");
    if (known) {      // zapis przez plik tymczasowy: drugi program nie zobaczy połowy pliku
        const std::string tmp = u8(path) + ".tmp" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        std::error_code ec;
        if (writeAllFile(tmp, blob)) { fs::rename(fs::u8path(tmp), path, ec); if (ec) fs::remove(fs::u8path(tmp), ec); }
    }
    return blob;
}

GT globalType(const Value& v) { return v.isBool() ? GT::Bool : v.isInt() ? GT::I64 : v.isFloat() ? GT::F64 : GT::BufU8; }

void prepare(Interp& I, Kernel& k) {
    if (k.ready)        // zmienna modułu mogła zmienić typ od ostatniego uruchomienia
        for (auto& g : k.unit.globals) { auto* v = g.env->find(g.name); if (!v || globalType(v->v) != g.t) k.ready = false; }
    if (k.ready) return;
    translate(I, k);
    k.ready = true;
    k.code.on.clear();
    k.code.src = k.unit.src;
}
Loaded& load(Interp& I, Cu& c, Dev& d, const StrmRef& st, Code& k) {
    auto it = k.on.find(st.get());
    if (it != k.on.end()) return it->second;
    const std::string blob = compile(I, d.arch, k);
    Loaded l;
    const std::string what = "ładowanie kernela '" + k.name + "'";
    check(I, c, c.ModuleLoadData(&l.m, blob.c_str()), what);
    check(I, c, c.ModuleGetFunction(&l.fn, l.m, "axk"), what);
    check(I, c, c.FuncGetAttribute(&l.maxThreads, 0, l.fn), what);
    return k.on[st.get()] = l;
}

// Wspólne uruchomienie kernela użytkownika i operacji na tensorach. Kernele z różnych strumieni używające tego samego
// bufora (gdy choć jeden zapisuje) czekają na siebie na karcie, w kolejności uruchomienia.
LaunchRef submit(Interp& I, Cu& c, Dev& d, const StrmRef& st, Loaded& k, const std::string& name, std::vector<std::pair<Value, bool>> uses,
                 const int64_t g[3], const int64_t b[3], std::vector<void*> args) {
    reap(c);
    auto l = std::make_shared<Launch>();
    l->name = name;
    l->st = st;
    const std::string what = "uruchomienie kernela '" + name + "'";
    for (auto& p : pending()) {
        if (p->done || p->st == st || p->st->dev != st->dev) continue;
        bool clash = false;
        for (auto& x : p->uses) for (auto& y : uses) clash = clash || (x.first.o.get() == y.first.o.get() && (x.second || y.second));
        if (clash) check(I, c, c.StreamWaitEvent(st->h, p->ev, 0), what);
    }
    for (auto& u : uses) {
        LaunchRef& w = as<BufObj>(u.first)->lastWrite;
        if (w && w->done && !w->cause) w = nullptr;
        if (w && std::find(l->deps.begin(), l->deps.end(), w) == l->deps.end()) l->deps.push_back(w);
    }
    if (d.errs.empty()) {
        void* h = nullptr;
        CUevent ev = nullptr;
        check(I, c, c.MemAllocHost(&h, sizeof(ErrDev)), what);
        check(I, c, c.EventCreate(&ev, 0), what);
        d.errs.push_back({(ErrDev*)h, ev});
    }
    l->err = d.errs.back().first;
    l->ev = d.errs.back().second;
    d.errs.pop_back();
    l->err->kind = 0;
    // Kernel zapisuje błąd prosto do pamięci komputera. Kopiowanie po każdym kernelu szeregowałoby strumienie: karta ma
    // jedną kolejkę kopiowania. Numer w tokenie odróżnia kolejne użycia tego samego miejsca po błędzie.
    unsigned long long token = (unsigned long long)l->err | ((unsigned long long)(failures() & 0xFFFF) << 48);
    args.insert(args.begin(), &token);
    CUresult r = c.LaunchKernel(k.fn, (unsigned)g[0], (unsigned)g[1], (unsigned)g[2], (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], 0, st->h, args.data(), nullptr);
    if (r) { d.errs.push_back({l->err, l->ev}); check(I, c, r, what); }
    r = c.EventRecord(l->ev, st->h);
    if (r) { c.StreamSynchronize(st->h); check(I, c, r, what); }
    for (auto& u : uses) if (u.second) as<BufObj>(u.first)->lastWrite = l;
    l->uses = std::move(uses);
    pending().push_back(l);
    return l;
}

// grid / block: liczba albo krotka do 3 liczb; N / 256 daje w Axiom float, więc całkowite wartości float są dozwolone
void dims(Interp& I, const Value& v, const char* name, int64_t out[3]) {
    out[0] = out[1] = out[2] = 1;
    std::vector<Value> items;
    if (isKind(v, Kind::Tuple)) items = as<TupleObj>(v)->items;
    else if (isKind(v, Kind::List)) items = as<ListObj>(v)->items;
    else items.push_back(v);
    if (items.empty() || items.size() > 3) I.raise("ValueError", std::string("cuda.launch: ") + name + " ma od 1 do 3 wymiarów");
    for (size_t i = 0; i < items.size(); i++) {
        const Value& x = items[i];
        if (x.isInt()) out[i] = x.i;
        else if (x.isFloat() && x.f == (double)(int64_t)x.f) out[i] = (int64_t)x.f;
        else I.raise("ValueError", std::string("cuda.launch: ") + name + " musi być liczbą całkowitą (jest " + I.str(x) + "); niepełny blok: (n + block - 1) // block");
        if (out[i] < 1 || out[i] > INT32_MAX) I.raise("ValueError", std::string("cuda.launch: ") + name + " musi być liczbą dodatnią");
    }
}

Value launchCall(Interp& I, Value self, Args& a) {
    auto* t = as<TupleObj>(self);
    Kernel& k = *kernelOf(t->items[0]);
    FuncDecl* d = k.f->decl;
    if (!a.kw.empty()) I.raise("TypeError", "kernel '" + d->name + "': argumenty podaje się w kolejności, bez nazw");
    if (a.pos.size() != d->params.size())
        I.raise("TypeError", "kernel '" + d->name + "' oczekuje " + std::to_string(d->params.size()) + " argumentów, podano " + std::to_string(a.pos.size()));
    prepare(I, k);      // najpierw błędy w kodzie: widać je także bez karty
    Cu& c = need(I);
    int64_t g[3], b[3];
    for (int i = 0; i < 3; i++) { g[i] = t->items[(size_t)(1 + i)].i; b[i] = t->items[(size_t)(4 + i)].i; }
    // karta: z argumentu stream / device, inaczej ta, na której są bufory, inaczej domyślna
    StreamObj* so = asStream(t->items[7]);
    int dev = so ? so->st->dev : t->items[8].isNone() ? -1 : cardArg(I, t->items[8], "cuda.launch");
    std::vector<Value> bufs(a.pos.size());
    for (size_t i = 0; i < a.pos.size(); i++) {
        if (BufObj* x = asBuf(a.pos[i])) { if (dev < 0 && !x->freed) dev = x->dev; bufs[i] = a.pos[i]; }
        else if (isTensor(a.pos[i]) && k.unit.params[i] >= GT::BufF32) {
            bufs[i] = tensorBuffer(a.pos[i]);
            if (bufs[i].isNone()) I.raise("TypeError", "kernel '" + d->name + "', parametr '" + nameOf(d->params[i].name) + "': tensor jest na CPU — przenieś go na kartę: " + nameOf(d->params[i].name) + ".to(gpu)");
            if (dev < 0) dev = asBuf(bufs[i])->dev;
        }
    }
    if (dev < 0) dev = c.cur;
    Dev& card = device(I, c, dev);
    const StrmRef st = so ? so->st : card.cur;
    Loaded& code = load(I, c, card, st, k.code);
    if (b[0] * b[1] > code.maxThreads || b[0] * b[1] * b[2] > code.maxThreads)
        I.raise("ValueError", "cuda.launch: block ma za dużo wątków (najwięcej dla tego kernela: " + std::to_string(code.maxThreads) + ")");
    // argumenty kernela
    union Slot { int64_t i; double f; float s; bool b; struct { CUdeviceptr p; int64_t n; } buf; struct { CUdeviceptr p; int64_t ds[8]; } ten; };
    std::vector<int64_t> globals(std::max<size_t>(1, k.unit.globals.size()), 0);
    for (size_t i = 0; i < k.unit.globals.size(); i++) {
        const Value& v = k.unit.globals[i].env->find(k.unit.globals[i].name)->v;
        if (v.isFloat()) std::memcpy(&globals[i], &v.f, 8);
        else globals[i] = v.isBool() ? (int64_t)v.b : v.i;
    }
    std::vector<Slot> slots(a.pos.size());
    std::vector<void*> ptrs{globals.data()};
    std::vector<std::pair<Value, bool>> uses;
    for (size_t i = 0; i < a.pos.size(); i++) {
        const GT pt = k.unit.params[i];
        const std::string pn = nameOf(d->params[i].name);
        if (pt >= GT::BufF32) {
            const std::string where = "kernel '" + d->name + "', parametr '" + pn + "': ";
            const std::string want = gtName(pt);
            BufObj* x = asBuf(bufs[i]);
            if (!x) I.raise("TypeError", where + "oczekiwano " + want + ", otrzymano '" + I.typeName(a.pos[i]) + "' (dane na kartę: buffer<T>(lista) albo tensor.to(gpu))");
            if (x->freed) I.raise("ValueError", where + "bufor został zwolniony (free)");
            if (x->dev != dev) I.raise("CudaError", where + "dane są na karcie gpu:" + std::to_string(x->dev) + ", a kernel działa na gpu:" + std::to_string(dev) + " — przenieś je: " + pn + ".to(" + std::to_string(dev) + ")");
            int dt = 0, rank = 1;
            int64_t off = 0, dim[4] = {x->n, 1, 1, 1}, str[4] = {1, 1, 1, 1};
            const bool ten = isTensor(a.pos[i]);
            if (ten) rank = tensorView(a.pos[i], dt, off, dim, str);
            else dt = (int)x->t - (int)GT::BufF32;
            auto mismatch = [&] { I.raise("TypeError", where + "oczekiwano " + want + ", otrzymano " + (ten ? tensorTypeName(a.pos[i]) : gtName(x->t))); };
            const int64_t es = (int64_t)elemSize(x->t);
            if (pt < GT::Ten0) {
                int64_t n = x->n;
                if ((int)pt - (int)GT::BufF32 != dt) mismatch();
                if (ten && !tensorContiguous(a.pos[i], n)) I.raise("ValueError", where + "tensor nie leży w pamięci po kolei (wycinek albo transpozycja) — przekaż kopię: " + pn + ".copy()");
                slots[i].buf.p = x->p + (CUdeviceptr)(off * es);
                slots[i].buf.n = n;
            } else {
                const int pr = ((int)pt - (int)GT::Ten0) % 4 + 1;
                if (((int)pt - (int)GT::Ten0) / 4 != dt || pr != rank) mismatch();
                slots[i].ten.p = x->p + (CUdeviceptr)(off * es);
                for (int k2 = 0; k2 < rank; k2++) { slots[i].ten.ds[k2] = dim[k2]; slots[i].ten.ds[rank + k2] = str[k2]; }
            }
            uses.emplace_back(bufs[i], d->params[i].mode == ParamMode::Mut);
        } else {
            Value v = I.coerce(a.pos[i], d->params[i].type, k.f->closure, pn.c_str());
            if (pt == GT::Bool) slots[i].b = v.b;
            else if (pt == GT::I64) slots[i].i = v.isBool() ? (int64_t)v.b : v.i;
            else if (pt == GT::F32) slots[i].s = (float)v.num();
            else slots[i].f = v.num();
        }
        ptrs.push_back(&slots[i]);
    }
    device(I, c, dev);
    LaunchRef l = submit(I, c, card, st, code, d->name, std::move(uses), g, b, std::move(ptrs));
    Interp* ip = &I;
    const int line = I.curLine;
    const std::string* file = I.curFile;
    Value task = schedSpawn(I, [ip, l, line, file]() -> Value {
        using clk = std::chrono::steady_clock;
        const auto t0 = clk::now();
        while (!l->done) {
            Cu& c2 = driver();
            if (poll(c2, l)) break;
            // krótkie kernele: czekanie aktywne; dłuższe: odpytywanie co pół milisekundy (inne zadania działają w tym czasie)
            const double now = std::chrono::duration<double>(clk::now().time_since_epoch()).count();
            const double until = clk::now() - t0 < std::chrono::milliseconds(2) ? now : now + 0.0005;
            schedWait(*ip, [l, &c2, until] {
                return poll(c2, l) || std::chrono::duration<double>(clk::now().time_since_epoch()).count() >= until + 1e-6;
            }, until);
        }
        ip->curLine = line;
        ip->curFile = file;
        if (l->failed()) { if (!l->delivered) raiseError(*ip, driver(), l); return Value(); }
        l->task = Value();
        pending().remove(l);
        return Value();
    }, d->name);
    if (!l->done || (l->failed() && !l->delivered)) l->task = task;
    return task;
}

Value cLaunch(Interp& I, Value, Args& a) {
    if (a.pos.size() != 1) I.raise("TypeError", "cuda.launch(kernel, grid = ..., block = 256, stream = ..., device = ...)(argumenty)");
    Kernel* k = kernelOf(a.pos[0]);
    if (!k || k->device) I.raise("TypeError", "cuda.launch: pierwszym argumentem musi być funkcja z @cuda");
    Value grid, block = Value::integer(256), stream, dev;
    for (auto& kv : a.kw) {
        const std::string& n = nameOf(kv.first);
        if (n == "grid") grid = kv.second;
        else if (n == "block") block = kv.second;
        else if (n == "stream") { if (!kv.second.isNone() && !asStream(kv.second)) I.raise("TypeError", "cuda.launch: stream musi być strumieniem z cuda.stream()"); stream = kv.second; }
        else if (n == "device") dev = kv.second;
        else I.raise("TypeError", "cuda.launch: nieznany argument '" + n + "' (grid, block, stream, device)");
    }
    if (grid.isNone()) I.raise("TypeError", "cuda.launch: podaj grid (liczbę bloków), np. grid = (n + 255) // 256");
    int64_t g[3], b[3];
    dims(I, grid, "grid", g);
    dims(I, block, "block", b);
    auto o = makeObj<BuiltinObj>("cuda.launch", launchCall);
    o->data = mkTuple({a.pos[0], Value::integer(g[0]), Value::integer(g[1]), Value::integer(g[2]), Value::integer(b[0]), Value::integer(b[1]), Value::integer(b[2]), stream, dev});
    return Value::obj(o);
}
Value cAvailable(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "cuda.is_available"); return Value::boolean(driver().ok); }
Value cCount(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "cuda.device_count"); return Value::integer(driver().ok ? driver().devices : 0); }
int cardOrCur(Interp& I, Args& a, const char* fnName) {
    argCount(I, a, 0, 1, fnName);
    return cardArg(I, a.pos.empty() ? Value() : a.pos[0], fnName);
}
Value cName(Interp& I, Value, Args& a) {
    const int i = cardOrCur(I, a, "cuda.device_name");
    Cu& c = need(I);
    char b[256] = {0};
    check(I, c, c.DeviceGetName(b, 255, device(I, c, i).dev), "cuda.device_name");
    return mkStr(b);
}
Value cMemory(Interp& I, Value, Args& a) {
    const int i = cardOrCur(I, a, "cuda.memory");
    Cu& c = need(I);
    Dev& d = device(I, c, i);
    reap(c);
    size_t fr = 0, total = 0;
    check(I, c, c.MemGetInfo(&fr, &total), "cuda.memory");
    Value t = mkTuple({Value::integer((int64_t)(fr + d.cached)), Value::integer((int64_t)total)});
    as<TupleObj>(t)->names = {intern("free"), intern("total")};
    return t;
}
Value cCurrent(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "cuda.current_device"); return Value::integer(need(I).cur); }
Value cSetDevice(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "cuda.set_device");
    const int i = cardArg(I, a.pos[0], "cuda.set_device");
    need(I).cur = i;
    return Value();
}
Value cSync(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "cuda.synchronize");
    Cu& c = need(I);
    finish(I, c, a.pos.empty() ? -1 : cardArg(I, a.pos[0], "cuda.synchronize"));
    return Value();
}
Value cSource(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "cuda.source");
    Kernel* k = kernelOf(a.pos[0]);
    if (!k || k->device) I.raise("TypeError", "cuda.source: argumentem musi być funkcja z @cuda");
    if (!k->ready) translate(I, *k);
    return mkStr(k->unit.src);
}
// ======================================================================= strumienie
Value cStream(Interp& I, Value, Args& a) {
    const Value spec = argOrKw(a, 0, "device");
    for (auto& kv : a.kw) if (nameOf(kv.first) != "device") I.raise("TypeError", "cuda.stream: nieznany argument '" + nameOf(kv.first) + "' (device)");
    a.kw.clear();
    argCount(I, a, 0, 1, "cuda.stream");
    const int dev = cardArg(I, spec, "cuda.stream");
    Cu& c = need(I);
    device(I, c, dev);
    auto s = makeObj<StreamObj>(g_streamCls, g_streamRef);
    s->st = std::make_shared<Strm>();
    s->st->dev = dev;
    check(I, c, c.StreamCreate(&s->st->h, 1), "cuda.stream");
    s->setField(intern("device"), Value::integer(dev));
    return Value::obj(s);
}
Value sSync(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "synchronize"); finish(I, need(I), -1, asStream(self)->st.get()); return Value(); }
Value sDone(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "done");
    reap(need(I));
    for (auto& l : pending()) if (!l->done && l->st == asStream(self)->st) return Value::boolean(false);
    return Value::boolean(true);
}
// następne kernele tego strumienia zaczekają na to, co już uruchomiono w innym
Value sWait(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "wait");
    StreamObj* o = asStream(a.pos[0]);
    if (!o) I.raise("TypeError", "wait(): argumentem musi być strumień z cuda.stream()");
    Cu& c = need(I);
    device(I, c, asStream(self)->st->dev);
    reap(c);
    LaunchRef last;
    for (auto& l : pending()) if (!l->done && l->st == o->st) last = l;
    if (last) check(I, c, c.StreamWaitEvent(asStream(self)->st->h, last->ev, 0), "wait");
    return Value();
}
Value sEnter(Interp& I, Value self, Args&) {
    auto* s = asStream(self);
    Dev& d = device(I, need(I), s->st->dev);
    s->outer.push_back(d.cur);
    d.cur = s->st;
    return self;
}
Value sExit(Interp& I, Value self, Args&) {
    auto* s = asStream(self);
    if (!s->outer.empty()) { device(I, need(I), s->st->dev).cur = s->outer.back(); s->outer.pop_back(); }
    return Value::boolean(false);
}
Value sRepr(Interp&, Value self, Args&) { return mkStr("cuda.stream(device = " + std::to_string(asStream(self)->st->dev) + ")"); }

Value onlyKernel(Interp& I, Value self, Args&) {
    I.raise("RuntimeError", as<StrObj>(self)->s + "() działa tylko wewnątrz funkcji @cuda");
}

} // namespace

FunctionObj* cudaFunction(const Value& v) { Kernel* k = kernelOf(v); return k ? k->f : nullptr; }

Value cudaMakeBuffer(Interp& I, const std::string& dtype, Args& a) {
    GT t;
    if (!dtypeOf(dtype, t)) I.raise("TypeError", "buffer<" + dtype + ">: typ elementu musi być jednym z: f32, f64, i32, i64, u8");
    Value dev;
    bufferArgs(I, a, dev);
    return newBuffer(I, t, a.pos[0], dev);
}

// ======================================================================= dla tensorów (tensor.cpp)
int gpuDevice(Interp& I, const Value& spec) { return deviceArg(I, spec); }
Value gpuBuffer(Interp& I, int dev, GT t, int64_t n, bool zero) { return allocBuffer(I, dev, t, n, zero); }
int gpuBufferInfo(Interp& I, const Value& buf, GT& t, int64_t& n, unsigned long long& addr) {
    BufObj* b = bufArg(I, buf);
    t = b->t; n = b->n; addr = b->p;
    return b->dev;
}
bool isGpuBuffer(const Value& v) { return asBuf(v) != nullptr; }
void gpuWrite(Interp& I, const Value& buf, int64_t off, const void* p, size_t n) {
    BufObj* b = bufArg(I, buf);
    Cu& c = need(I);
    waitWrite(I, c, b);
    waitUses(c, b);
    copyIn(I, b, off, p, n);
}
void gpuRead(Interp& I, const Value& buf, int64_t off, void* p, size_t n) { copyOut(I, bufArg(I, buf), off, p, n); }
Value gpuCopyTo(Interp& I, const Value& buf, int dev) { Args a; a.pos.push_back(Value::integer(dev)); return bTo(I, buf, a); }
void gpuRun(Interp& I, int dev, const std::string& name, const std::string& key, const std::function<std::string()>& src, int64_t blocks, int64_t block,
            std::vector<void*> args, std::vector<std::pair<Value, bool>> uses) {
    for (auto& u : uses) bufArg(I, u.first);
    Cu& c = need(I);
    Dev& d = device(I, c, dev);
    Code& k = tensorCode()[key];
    if (k.src.empty()) {
        std::string s = src();
        const size_t at = s.find("void axk(") + 9, body = s.find(") {\n", at) + 4;
        s.insert(body, "    AX_ENTER;\n");
        s.insert(at, "uint64_t ax_tok, ");
        k.name = name;
        k.src = cudaPrelude() + s;
    }
    const StrmRef st = d.cur;
    Loaded& l = load(I, c, d, st, k);
    const int64_t g[3] = {blocks, 1, 1}, b[3] = {block, 1, 1};
    submit(I, c, d, st, l, name, std::move(uses), g, b, std::move(args));
}

void installCuda(Interp& I, const EnvRef& builtins) {
    g_bufCls = nativeClass(I, "buffer", bufferCtor, {{"to_list", bToList}, {"to_matrix", bToMatrix}, {"write", bWrite}, {"free", bFree}, {"to", bTo},
                                                     {"__len__", bLen}, {"__getitem__", bGet}, {"__repr__", bRepr}, {"__str__", bRepr}});
    g_bufRef = refOf(I, g_bufCls);
    g_streamCls = nativeClass(I, "cuda.stream", nullptr, {{"synchronize", sSync}, {"done", sDone}, {"wait", sWait}, {"__enter__", sEnter}, {"__exit__", sExit}, {"__repr__", sRepr}, {"__str__", sRepr}});
    g_streamRef = refOf(I, g_streamCls);
    builtins->define(intern("buffer"), Value::obj(g_bufRef));
    builtins->define(intern("cuda"), module("cuda", {{"launch", fn("cuda.launch", cLaunch)}, {"is_available", fn("cuda.is_available", cAvailable)},
        {"device_count", fn("cuda.device_count", cCount)}, {"device_name", fn("cuda.device_name", cName)}, {"synchronize", fn("cuda.synchronize", cSync)},
        {"current_device", fn("cuda.current_device", cCurrent)}, {"set_device", fn("cuda.set_device", cSetDevice)}, {"memory", fn("cuda.memory", cMemory)},
        {"source", fn("cuda.source", cSource)}, {"stream", fn("cuda.stream", cStream)}, {"__call__", fn("cuda", cudaDecorator)}}));
    builtins->define(intern("device"), fn("device", deviceDecorator));
    std::vector<std::pair<const char*, Value>> g;
    for (const char* n : {"global_id", "local_id", "block_id", "block_size", "grid_size", "sync_threads", "shared", "atomic_add", "atomic_min", "atomic_max"}) {
        auto b = makeObj<BuiltinObj>(std::string("gpu.") + n, onlyKernel);
        b->data = mkStr(std::string("gpu.") + n);
        g.push_back({n, Value::obj(b)});
    }
    builtins->define(intern("gpu"), module("gpu", g));
}

} // namespace ax
