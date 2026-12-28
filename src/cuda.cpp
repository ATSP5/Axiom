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
    X(DeviceGet, "cuDeviceGet", (CUdevice*, int)) \
    X(DeviceGetCount, "cuDeviceGetCount", (int*)) \
    X(DeviceGetName, "cuDeviceGetName", (char*, int, CUdevice)) \
    X(DeviceGetAttribute, "cuDeviceGetAttribute", (int*, int, CUdevice)) \
    X(PrimaryCtxRetain, "cuDevicePrimaryCtxRetain", (CUcontext*, CUdevice)) \
    X(CtxSetCurrent, "cuCtxSetCurrent", (CUcontext)) \
    X(MemAlloc, "cuMemAlloc_v2", (CUdeviceptr*, size_t)) \
    X(MemFree, "cuMemFree_v2", (CUdeviceptr)) \
    X(MemAllocHost, "cuMemAllocHost_v2", (void**, size_t)) \
    X(MemcpyHtoD, "cuMemcpyHtoD_v2", (CUdeviceptr, const void*, size_t)) \
    X(MemcpyDtoH, "cuMemcpyDtoH_v2", (void*, CUdeviceptr, size_t)) \
    X(MemcpyDtoHAsync, "cuMemcpyDtoHAsync_v2", (void*, CUdeviceptr, size_t, CUstream)) \
    X(MemsetD8, "cuMemsetD8_v2", (CUdeviceptr, unsigned char, size_t)) \
    X(MemsetD8Async, "cuMemsetD8Async", (CUdeviceptr, unsigned char, size_t, CUstream)) \
    X(ModuleLoadData, "cuModuleLoadData", (CUmodule*, const void*)) \
    X(ModuleGetFunction, "cuModuleGetFunction", (CUfunction*, CUmodule, const char*)) \
    X(ModuleGetGlobal, "cuModuleGetGlobal_v2", (CUdeviceptr*, size_t*, CUmodule, const char*)) \
    X(FuncGetAttribute, "cuFuncGetAttribute", (int*, int, CUfunction)) \
    X(LaunchKernel, "cuLaunchKernel", (CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, CUstream, void**, void**)) \
    X(StreamCreate, "cuStreamCreate", (CUstream*, unsigned)) \
    X(StreamSynchronize, "cuStreamSynchronize", (CUstream)) \
    X(EventCreate, "cuEventCreate", (CUevent*, unsigned)) \
    X(EventRecord, "cuEventRecord", (CUevent, CUstream)) \
    X(EventQuery, "cuEventQuery", (CUevent)) \
    X(GetErrorName, "cuGetErrorName", (CUresult, const char**)) \
    X(GetErrorString, "cuGetErrorString", (CUresult, const char**))

struct Cu {
#define X(n, sym, args) CUresult(AX_CU* n) args = nullptr;
    AX_CU_API(X)
#undef X
    bool ok = false;
    std::string why;                  // dlaczego CUDA jest niedostępna
    int devices = 0, arch = 0;        // arch: np. 120 dla sm_120
    CUdevice dev = 0;
    CUcontext ctx = nullptr;
    CUstream stream = nullptr;        // jeden strumień: kernele i kopiowania wykonują się w kolejności uruchomienia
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

Cu& driver() {
    static Cu c;
    static bool done = false;
    if (done) { if (c.ok) c.CtxSetCurrent(c.ctx); return c; }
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
    auto bad = [&](CUresult r, const char* what) { if (r) c.why = std::string(what) + ": " + cuMessage(c, r); return r != 0; };
    if (bad(c.Init(0), "nie można uruchomić CUDA") || bad(c.DeviceGetCount(&c.devices), "nie można uruchomić CUDA")) return c;
    if (c.devices == 0) { c.why = "nie znaleziono karty NVIDIA"; return c; }
    int major = 0, minor = 0;
    if (bad(c.DeviceGet(&c.dev, 0), "nie można otworzyć karty") || bad(c.DeviceGetAttribute(&major, 75, c.dev), "nie można otworzyć karty") ||
        bad(c.DeviceGetAttribute(&minor, 76, c.dev), "nie można otworzyć karty") || bad(c.PrimaryCtxRetain(&c.ctx, c.dev), "nie można otworzyć karty") ||
        bad(c.CtxSetCurrent(c.ctx), "nie można otworzyć karty") || bad(c.StreamCreate(&c.stream, 0), "nie można otworzyć karty")) return c;
    c.arch = major * 10 + minor;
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

struct BufObj : InstanceObj {
    CUdeviceptr p = 0;
    int64_t n = 0;
    GT t = GT::BufF32;
    bool freed = false;
    using InstanceObj::InstanceObj;
    ~BufObj() override { release(); }
    void release() {        // uruchomione kernele trzymają referencje do swoich buforów, więc tu nikt już nie czyta
        if (p) { Cu& c = driver(); if (c.ok) c.MemFree(p); }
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
struct ErrDev { int kind, pad; int64_t a, b, tid[3]; char msg[208]; };   // jak AxErrDev w kernelu (jit.cpp)

struct Launch {
    std::string name;
    ErrDev* err = nullptr;            // pamięć stronicowana na stałe: kopia błędu z karty
    CUevent ev = nullptr;
    std::vector<Value> keep;          // argumenty (bufory) żyją do końca kernela
    Value task;                       // zadanie zwrócone przez cuda.launch (tylko do czasu zakończenia)
    bool done = false, delivered = false;
    CUresult rc = 0;
    int kind = 0;
    std::string msg;
};
using LaunchRef = std::shared_ptr<Launch>;
std::list<LaunchRef>& pending() { static auto* l = new std::list<LaunchRef>(); return *l; }     // celowo bez niszczenia przy wyjściu
std::vector<std::pair<ErrDev*, CUevent>>& pool() { static auto* p = new std::vector<std::pair<ErrDev*, CUevent>>(); return *p; }

const char* errorName(int kind) {
    static const char* n[] = {"RuntimeError", "ZeroDivisionError", "IndexError", "ValueError", "OverflowError", "TypeError", "RuntimeError", "AssertionError"};
    return kind > 0 && kind < 8 ? n[kind] : "RuntimeError";
}

bool poll(Cu& c, const LaunchRef& l) {
    if (l->done) return true;
    CUresult r = c.EventQuery(l->ev);
    if (r == kNotReady) return false;
    l->done = true;
    l->rc = r;
    l->keep.clear();
    if (!r && l->err->kind) {
        l->kind = l->err->kind;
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
    if (!r) pool().push_back({l->err, l->ev});
    l->err = nullptr;
    return true;
}
void reap(Cu& c) {
    auto& q = pending();
    for (auto it = q.begin(); it != q.end();) {
        if (!poll(c, *it)) break;                       // jeden strumień: kończą się po kolei
        if ((*it)->rc || (*it)->kind) ++it;             // błąd czeka na odebranie
        else it = q.erase(it);
    }
}
[[noreturn]] void fail(Interp& I, Cu& c, const LaunchRef& l) {
    l->delivered = true;
    if (isKind(l->task, Kind::Task)) as<TaskObj>(l->task)->observed = true;      // błąd odebrany tutaj nie jest raportowany drugi raz
    l->task = Value();
    LaunchRef keep = l;
    pending().remove(keep);
    if (l->rc) I.raise("CudaError", "kernel '" + l->name + "': " + cuMessage(c, l->rc));
    I.raise(errorName(l->kind), l->msg);
}
// Czeka na wszystkie kernele; nieodebrany błąd któregoś z nich jest zgłaszany tutaj (wyniki byłyby niepełne).
void finish(Interp& I, Cu& c) {
    CUresult r = c.StreamSynchronize(c.stream);
    reap(c);
    std::vector<LaunchRef> all(pending().begin(), pending().end());
    for (auto& l : all) if (l->done && !l->delivered && (l->rc || l->kind)) fail(I, c, l);
    check(I, c, r, "cuda.synchronize");
}

std::string readBack(Interp& I, BufObj* b, int64_t from, int64_t n) {
    Cu& c = need(I);
    finish(I, c);
    const size_t es = elemSize(b->t);
    std::string out((size_t)n * es, '\0');
    if (n) check(I, c, c.MemcpyDtoH(&out[0], b->p + (CUdeviceptr)((size_t)from * es), out.size()), "odczyt bufora");
    return out;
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
    finish(I, c);
    if (b->n) check(I, c, c.MemcpyHtoD(b->p, d.data(), d.size()), "zapis bufora");
    return Value();
}
Value bFree(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "free");
    BufObj* b = asBuf(self);
    if (b && !b->freed) { Cu& c = need(I); c.StreamSynchronize(c.stream); reap(c); b->release(); }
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

Value newBuffer(Interp& I, GT t, const Value& src) {
    std::string data;
    int64_t n;
    if (src.isInt()) {
        n = src.i;
        if (n < 0) I.raise("ValueError", "rozmiar bufora nie może być ujemny");
        if (n > (int64_t)1 << 40) I.raise("ValueError", "rozmiar bufora jest za duży");
    } else { data = pack(I, t, src); n = (int64_t)(data.size() / elemSize(t)); }
    Cu& c = need(I);
    reap(c);
    auto b = makeObj<BufObj>(g_bufCls, g_bufRef);
    Value v = Value::obj(b);
    b->t = t;
    b->n = n;
    const size_t bytes = (size_t)n * elemSize(t);
    if (bytes) {
        CUresult r = c.MemAlloc(&b->p, bytes);
        if (r) b->p = 0;
        check(I, c, r, "buffer<" + std::string(dtypeName(t)) + ">(" + std::to_string(n) + ")");
        check(I, c, data.empty() ? c.MemsetD8(b->p, 0, bytes) : c.MemcpyHtoD(b->p, data.data(), bytes), "zapis bufora");
    }
    b->setField(intern("dtype"), mkStr(dtypeName(t)));
    b->setField(intern("size"), Value::integer(n));
    return v;
}
// buffer(lista) bez typu: int -> i64, float -> f64
Value bufferCtor(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "buffer");
    if (a.pos[0].isInt()) I.raise("TypeError", "buffer(n): podaj typ elementów, np. buffer<f32>(n)");
    GT t = GT::BufF64;
    if (isKind(a.pos[0], Kind::Bytes)) t = GT::BufU8;
    else if (isKind(a.pos[0], Kind::List)) {
        auto& it = as<ListObj>(a.pos[0])->items;
        if (!it.empty() && std::all_of(it.begin(), it.end(), [](const Value& v) { return v.isInt(); })) t = GT::BufI64;
    }
    return newBuffer(I, t, a.pos[0]);
}

// ======================================================================= kernele
struct Kernel {
    FunctionObj* f = nullptr;
    Value keep;
    bool device = false, checked = true, fast = false;
    bool ready = false;               // przetłumaczony i załadowany
    CudaUnit unit;
    CUfunction fn = nullptr;
    CUdeviceptr err = 0;
    int maxThreads = 0;
};
std::vector<std::unique_ptr<Kernel>>& kernels() { static auto* k = new std::vector<std::unique_ptr<Kernel>>(); return *k; }

Value hostCall(Interp& I, Value self, Args&) {
    Kernel& k = *kernels()[(size_t)self.i];
    const std::string& n = k.f->decl->name;
    if (k.device) I.raise("TypeError", "funkcja @device '" + n + "' działa tylko wewnątrz kernela @cuda");
    I.raise("TypeError", "kernel @cuda '" + n + "' uruchamia się przez: await cuda.launch(" + n + ", grid = ..., block = ...)(argumenty)");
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
    k->fast = fast;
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

std::string compile(Interp& I, Cu& c, Kernel& k) {
    const std::string opts = "sm_" + std::to_string(c.arch) + (k.fast ? "|fast" : "|fmad=false");
    const std::string file = "axcuda_" + hashName(k.unit.src + "|" + opts) + ".cubin";
    const fs::path path = fs::u8path(jitCacheDir(I)) / fs::u8path(file);
    std::string blob;
    if (embeddedNative(file, blob) && !blob.empty()) return blob;
    if (readAllFile(u8(path), blob) && !blob.empty()) return blob;
    Rtc& r = nvrtc();
    if (!r.ok) I.raise("CudaError", "nie można skompilować kernela '" + k.f->decl->name + "': " + r.why);
    // cubin działa także ze sterownikiem starszym niż Toolkit; PTX tylko dla karty nowszej niż znana NVRTC
    int cnt = 0, best = 0;
    bool known = false;
    r.GetNumSupportedArchs(&cnt);
    std::vector<int> archs((size_t)std::max(cnt, 1));
    r.GetSupportedArchs(archs.data());
    for (int i = 0; i < cnt; i++) { known = known || archs[(size_t)i] == c.arch; if (archs[(size_t)i] <= c.arch) best = std::max(best, archs[(size_t)i]); }
    if (!known && !best) I.raise("CudaError", "ten CUDA Toolkit nie obsługuje karty o architekturze sm_" + std::to_string(c.arch) + " — zainstaluj starszą wersję");
    const std::string arch = known ? "-arch=sm_" + std::to_string(c.arch) : "-arch=compute_" + std::to_string(best);
    std::vector<const char*> o{arch.c_str(), "-std=c++17", "-w"};
    o.push_back(k.fast ? "-use_fast_math" : "-fmad=false");      // bez FMA: + - * / dają te same bity co na CPU
    nvrtcProgram p = nullptr;
    if (int e = r.CreateProgram(&p, k.unit.src.c_str(), "axiom_kernel.cu", 0, nullptr, nullptr)) I.raise("CudaError", "NVRTC: błąd " + std::to_string(e));
    const int rc = r.CompileProgram(p, (int)o.size(), o.data());
    if (rc) {
        size_t n = 0;
        r.GetProgramLogSize(p, &n);
        std::string log(n + 1, '\0');
        r.GetProgramLog(p, &log[0]);
        log.resize(std::strlen(log.c_str()));
        if (log.size() > 1200) log.resize(1200);
        r.DestroyProgram(&p);
        I.raise("CudaError", "kompilacja kernela '" + k.f->decl->name + "' nie powiodła się (NVRTC, kod " + std::to_string(rc) + "):\n" + log);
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
    translate(I, k);    // najpierw błędy w kodzie: widać je także bez karty
    Cu& c = need(I);
    std::string blob = compile(I, c, k);
    CUmodule m = nullptr;
    const std::string what = "ładowanie kernela '" + k.f->decl->name + "'";
    check(I, c, c.ModuleLoadData(&m, blob.c_str()), what);
    check(I, c, c.ModuleGetFunction(&k.fn, m, "axk"), what);
    size_t n = 0;
    check(I, c, c.ModuleGetGlobal(&k.err, &n, m, "ax_errv"), what);
    if (n != sizeof(ErrDev)) I.raise("CudaError", what + ": niezgodna wersja kodu — usuń katalog .axcache");
    check(I, c, c.FuncGetAttribute(&k.maxThreads, 0, k.fn), what);
    k.ready = true;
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
    prepare(I, k);
    Cu& c = need(I);
    reap(c);
    int64_t g[3], b[3];
    for (int i = 0; i < 3; i++) { g[i] = t->items[(size_t)(1 + i)].i; b[i] = t->items[(size_t)(4 + i)].i; }
    if (b[0] * b[1] > k.maxThreads || b[0] * b[1] * b[2] > k.maxThreads)
        I.raise("ValueError", "cuda.launch: block ma za dużo wątków (najwięcej dla tego kernela: " + std::to_string(k.maxThreads) + ")");
    // argumenty kernela
    union Slot { int64_t i; double f; float s; bool b; struct { CUdeviceptr p; int64_t n; } buf; };
    std::vector<int64_t> globals(std::max<size_t>(1, k.unit.globals.size()), 0);
    for (size_t i = 0; i < k.unit.globals.size(); i++) {
        const Value& v = k.unit.globals[i].env->find(k.unit.globals[i].name)->v;
        if (v.isFloat()) std::memcpy(&globals[i], &v.f, 8);
        else globals[i] = v.isBool() ? (int64_t)v.b : v.i;
    }
    std::vector<Slot> slots(a.pos.size());
    std::vector<void*> ptrs{globals.data()};
    auto l = std::make_shared<Launch>();
    l->name = d->name;
    for (size_t i = 0; i < a.pos.size(); i++) {
        const GT pt = k.unit.params[i];
        const std::string pn = nameOf(d->params[i].name);
        if (pt >= GT::BufF32) {
            BufObj* x = asBuf(a.pos[i]);
            if (!x) I.raise("TypeError", "kernel '" + d->name + "', parametr '" + pn + "': oczekiwano buffer<" + dtypeName(pt) + ">, otrzymano '" + I.typeName(a.pos[i]) + "' (dane na kartę: buffer<" + dtypeName(pt) + ">(lista))");
            if (x->freed) I.raise("ValueError", "kernel '" + d->name + "', parametr '" + pn + "': bufor został zwolniony (free)");
            if (x->t != pt) I.raise("TypeError", "kernel '" + d->name + "', parametr '" + pn + "': oczekiwano buffer<" + dtypeName(pt) + ">, otrzymano buffer<" + dtypeName(x->t) + ">");
            slots[i].buf.p = x->p;
            slots[i].buf.n = x->n;
            l->keep.push_back(a.pos[i]);
        } else {
            Value v = I.coerce(a.pos[i], d->params[i].type, k.f->closure, pn.c_str());
            if (pt == GT::Bool) slots[i].b = v.b;
            else if (pt == GT::I64) slots[i].i = v.isBool() ? (int64_t)v.b : v.i;
            else if (pt == GT::F32) slots[i].s = (float)v.num();
            else slots[i].f = v.num();
        }
        ptrs.push_back(&slots[i]);
    }
    const std::string what = "uruchomienie kernela '" + d->name + "'";
    if (pool().empty()) {
        void* h = nullptr;
        CUevent ev = nullptr;
        check(I, c, c.MemAllocHost(&h, sizeof(ErrDev)), what);
        check(I, c, c.EventCreate(&ev, 0), what);
        pool().push_back({(ErrDev*)h, ev});
    }
    l->err = pool().back().first;
    l->ev = pool().back().second;
    pool().pop_back();
    l->err->kind = 0;
    CUresult r = c.LaunchKernel(k.fn, (unsigned)g[0], (unsigned)g[1], (unsigned)g[2], (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], 0, c.stream, ptrs.data(), nullptr);
    if (r) { pool().push_back({l->err, l->ev}); check(I, c, r, what); }
    // błąd z karty wraca w tym samym strumieniu, a zmienna w module jest zerowana dla następnego uruchomienia
    r = c.MemcpyDtoHAsync(l->err, k.err, sizeof(ErrDev), c.stream);
    if (!r) r = c.MemsetD8Async(k.err, 0, sizeof(ErrDev), c.stream);
    if (!r) r = c.EventRecord(l->ev, c.stream);
    if (r) { c.StreamSynchronize(c.stream); check(I, c, r, what); }
    pending().push_back(l);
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
        l->task = Value();
        if (l->rc || l->kind) fail(*ip, driver(), l);
        pending().remove(l);
        return Value();
    }, d->name);
    if (!as<TaskObj>(task)->done) l->task = task;
    return task;
}

Value cLaunch(Interp& I, Value, Args& a) {
    if (a.pos.size() != 1) I.raise("TypeError", "cuda.launch(kernel, grid = ..., block = 256)(argumenty)");
    Kernel* k = kernelOf(a.pos[0]);
    if (!k || k->device) I.raise("TypeError", "cuda.launch: pierwszym argumentem musi być funkcja z @cuda");
    Value grid, block = Value::integer(256);
    for (auto& kv : a.kw) {
        const std::string& n = nameOf(kv.first);
        if (n == "grid") grid = kv.second;
        else if (n == "block") block = kv.second;
        else I.raise("TypeError", "cuda.launch: nieznany argument '" + n + "' (grid, block)");
    }
    if (grid.isNone()) I.raise("TypeError", "cuda.launch: podaj grid (liczbę bloków), np. grid = (n + 255) // 256");
    int64_t g[3], b[3];
    dims(I, grid, "grid", g);
    dims(I, block, "block", b);
    auto o = makeObj<BuiltinObj>("cuda.launch", launchCall);
    o->data = mkTuple({a.pos[0], Value::integer(g[0]), Value::integer(g[1]), Value::integer(g[2]), Value::integer(b[0]), Value::integer(b[1]), Value::integer(b[2])});
    return Value::obj(o);
}
Value cAvailable(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "cuda.is_available"); return Value::boolean(driver().ok); }
Value cCount(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "cuda.device_count"); return Value::integer(driver().ok ? driver().devices : 0); }
Value cName(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 0, "cuda.device_name");
    Cu& c = need(I);
    char b[256] = {0};
    check(I, c, c.DeviceGetName(b, 255, c.dev), "cuda.device_name");
    return mkStr(b);
}
Value cSync(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "cuda.synchronize"); finish(I, need(I)); return Value(); }
Value cSource(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "cuda.source");
    Kernel* k = kernelOf(a.pos[0]);
    if (!k || k->device) I.raise("TypeError", "cuda.source: argumentem musi być funkcja z @cuda");
    if (!k->ready) translate(I, *k);
    return mkStr(k->unit.src);
}
Value cStream(Interp& I, Value, Args&) {
    I.raise("NotImplementedError", "cuda.stream(): własne strumienie nie są jeszcze obsługiwane — kernele wykonują się w kolejności uruchomienia");
}
Value onlyKernel(Interp& I, Value self, Args&) {
    I.raise("RuntimeError", as<StrObj>(self)->s + "() działa tylko wewnątrz funkcji @cuda");
}

} // namespace

FunctionObj* cudaFunction(const Value& v) { Kernel* k = kernelOf(v); return k ? k->f : nullptr; }

Value cudaMakeBuffer(Interp& I, const std::string& dtype, Args& a) {
    GT t;
    if (!dtypeOf(dtype, t)) I.raise("TypeError", "buffer<" + dtype + ">: typ elementu musi być jednym z: f32, f64, i32, i64, u8");
    argCount(I, a, 1, 1, "buffer");
    return newBuffer(I, t, a.pos[0]);
}

void installCuda(Interp& I, const EnvRef& builtins) {
    g_bufCls = nativeClass(I, "buffer", bufferCtor, {{"to_list", bToList}, {"to_matrix", bToMatrix}, {"write", bWrite}, {"free", bFree},
                                                     {"__len__", bLen}, {"__getitem__", bGet}, {"__repr__", bRepr}, {"__str__", bRepr}});
    g_bufRef = refOf(I, g_bufCls);
    builtins->define(intern("buffer"), Value::obj(g_bufRef));
    builtins->define(intern("cuda"), module("cuda", {{"launch", fn("cuda.launch", cLaunch)}, {"is_available", fn("cuda.is_available", cAvailable)},
        {"device_count", fn("cuda.device_count", cCount)}, {"device_name", fn("cuda.device_name", cName)}, {"synchronize", fn("cuda.synchronize", cSync)},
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
