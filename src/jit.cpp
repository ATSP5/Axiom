// Axiom — @jit / @aot / @inline / @parallel: kompilacja typowanych funkcji do kodu natywnego.
// Funkcja jest analizowana (wnioskowanie typów zmiennych lokalnych), tłumaczona na C++ i kompilowana
// kompilatorem systemowym (MSVC cl / c++) do biblioteki w katalogu .axcache; kolejne uruchomienia
// korzystają z pamięci podręcznej. Konstrukcje spoza typowanego podzbioru (obiekty, teksty, wyjątki...)
// powodują wykonanie funkcji w interpreterze — zachowanie programu się nie zmienia.
// Typy natywne: bool, int (64 bity), float (f64), Matrix, List<f64>, List<int>.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "interp.h"
#include "tools.h"
#include "cuda.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <set>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace ax {

namespace fs = std::filesystem;

namespace {

// ======================================================================= interfejs binarny (wspólny z kodem generowanym)
struct AxMatH { double* d; int64_t r, c; void* h; };
struct AxArrH { void* p; int64_t n; };
struct AxTenH { void* p; int64_t ds[8]; };
union AxValH { int64_t i; double f; AxMatH m; AxArrH a; AxTenH t; };
struct AxCtxH { int err; char msg[256]; void* host; void (*mat_new)(AxCtxH*, int64_t, int64_t, double, AxMatH*); };
using JitFnPtr = int (*)(AxCtxH*, const AxValH*, const AxValH*, AxValH*);

const char* kPrelude1 = R"AXP(
#include <cstdint>
#include <cmath>
#include <cstring>
#include <cstdio>
#ifdef AX_PARALLEL
#include <thread>
#include <vector>
#include <atomic>
#endif
#ifdef _WIN32
#define AX_EXPORT extern "C" __declspec(dllexport)
#define AX_INLINE static __forceinline
#else
#define AX_EXPORT extern "C" __attribute__((visibility("default")))
#define AX_INLINE static inline __attribute__((always_inline))
#endif
struct AxMat { double* d; int64_t r, c; void* h; };
struct AxArrF { double* p; int64_t n; };
struct AxArrI { int64_t* p; int64_t n; };
template <class T, int R> struct AxTen { T* p; int64_t d[R], s[R]; };
struct AxTenV { void* p; int64_t ds[8]; };
union AxVal { int64_t i; double f; AxMat m; AxArrF af; AxArrI ai; AxTenV t; };
template <class A> static inline A ax_ten(const AxTenV& v) { A a; memcpy(&a, &v, sizeof a); return a; }
struct AxCtx { int err; char msg[256]; void* host; void (*mat_new)(AxCtx*, int64_t, int64_t, double, AxMat*); };
struct AxErr { int kind; char msg[256]; };
[[noreturn]] static void ax_throw(int kind, const char* fmt, long long a = 0) { AxErr e; e.kind = kind; snprintf(e.msg, sizeof e.msg, fmt, a); throw e; }
static inline double ax_div(double a, double b) { if (b == 0) ax_throw(1, "dzielenie przez zero"); return a / b; }
static inline int64_t ax_floordiv(int64_t a, int64_t b) { if (b == 0) ax_throw(1, "dzielenie całkowite przez zero"); int64_t q = a / b; if ((a % b != 0) && ((a < 0) != (b < 0))) q--; return q; }
static inline double ax_ffloordiv(double a, double b) { if (b == 0) ax_throw(1, "dzielenie całkowite przez zero"); return std::floor(a / b); }
static inline int64_t ax_mod(int64_t a, int64_t b) { if (b == 0) ax_throw(1, "modulo przez zero"); int64_t m = a % b; if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
// dzielnik dodatni znany w czasie kompilacji (potęgi dwójki: przesunięcie i maska, bez wywołania)
static inline int64_t ax_floordiv_p(int64_t a, int64_t b) { int64_t q = a / b; return q + ((a - q * b) >> 63); }
static inline int64_t ax_mod_p(int64_t a, int64_t b) { int64_t m = a % b; return m + ((m >> 63) & b); }
// cały przedział indeksów first..last mieści się w wymiarze d
static inline bool ax_in(int64_t first, int64_t last, int64_t d) { return (uint64_t)first < (uint64_t)d && (uint64_t)last < (uint64_t)d; }
static inline double ax_fmod(double a, double b) { if (b == 0) ax_throw(1, "modulo przez zero"); double m = std::fmod(a, b); if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
static inline int64_t ax_ipow(int64_t b, int64_t e) { if (e < 0) ax_throw(3, "ujemny wykładnik całkowity w kodzie @jit (użyj wykładnika float)"); int64_t r = 1; while (e > 0) { if (e & 1) r *= b; e >>= 1; if (e) b *= b; } return r; }
static inline int64_t ax_shl(int64_t a, int64_t b) { if (b < 0) ax_throw(3, "ujemne przesunięcie"); return b >= 64 ? 0 : (int64_t)((uint64_t)a << b); }
static inline int64_t ax_shr(int64_t a, int64_t b) { if (b < 0) ax_throw(3, "ujemne przesunięcie"); return b >= 64 ? (a < 0 ? -1 : 0) : a >> b; }
static inline int64_t ax_rng(int64_t v, int64_t lo, int64_t hi, const char* tn) { if (v < lo || v > hi) { AxErr e; e.kind = 4; snprintf(e.msg, sizeof e.msg, "wartość %lld poza zakresem typu %s", (long long)v, tn); throw e; } return v; }
static inline double ax_sqrt(double x) { if (x < 0) ax_throw(3, "sqrt() z liczby ujemnej (w kodzie @jit nie ma liczb zespolonych)"); return std::sqrt(x); }
static inline double ax_log(double x) { if (x <= 0) ax_throw(3, "log() z liczby niedodatniej"); return std::log(x); }
static inline double ax_log10(double x) { if (x <= 0) ax_throw(3, "log10() z liczby niedodatniej"); return std::log10(x); }
static inline double ax_log2(double x) { if (x <= 0) ax_throw(3, "log2() z liczby niedodatniej"); return std::log2(x); }
static inline int64_t ax_f2i(double x) { if (!(x > -9.3e18 && x < 9.3e18)) ax_throw(4, "liczba poza zakresem i64"); return (int64_t)x; }
static inline int64_t ax_count_incl(int64_t lo, int64_t hi, int64_t st) { if (st == 0) ax_throw(3, "krok zakresu nie może być zerem"); return st > 0 ? (hi >= lo ? (hi - lo) / st + 1 : 0) : (lo >= hi ? (lo - hi) / (-st) + 1 : 0); }
static inline int64_t ax_count_excl(int64_t lo, int64_t hi, int64_t st) { if (st == 0) ax_throw(3, "range(): krok nie może być zerem"); return st > 0 ? (hi > lo ? (hi - lo + st - 1) / st : 0) : (lo > hi ? (lo - hi - st - 1) / (-st) : 0); }
static inline double ax_frange_tol(double lo, double hi, double s) { return 3 * 2.220446049250313e-16 * std::fmax(std::fabs(lo), std::fabs(hi)) / std::fabs(s) + 1e-10; }
static inline int64_t ax_frange_n(double lo, double hi, double s) { if (s == 0) ax_throw(3, "krok zakresu nie może być zerem"); double q = (hi - lo) / s, tol = ax_frange_tol(lo, hi, s); if (q < -tol) return 0; return (int64_t)std::floor(q + tol) + 1; }
static inline double ax_frange_x(double lo, double hi, double s, int64_t k, int64_t n) { double x = lo + (double)k * s; if (k == n - 1 && std::fabs(x - hi) <= ax_frange_tol(lo, hi, s) * std::fabs(s)) x = hi; return x; }
)AXP";

const char* kPrelude2 = R"AXP(
#ifndef AX_NOCHECK
static inline double& ax_at2(const AxMat& m, int64_t i, int64_t j) { if (i < 0) i += m.r; if (j < 0) j += m.c; if ((uint64_t)i >= (uint64_t)m.r) ax_throw(2, "indeks wiersza poza zakresem (%lld)", m.r); if ((uint64_t)j >= (uint64_t)m.c) ax_throw(2, "indeks kolumny poza zakresem (%lld)", m.c); return m.d[i * m.c + j]; }
static inline double& ax_at1(const AxMat& m, int64_t i) { int64_t n = m.r * m.c; if (m.r != 1 && m.c != 1) ax_throw(5, "w kodzie @jit pojedynczy indeks działa tylko dla wektorów (użyj A[i, j])"); if (i < 0) i += n; if ((uint64_t)i >= (uint64_t)n) ax_throw(2, "indeks elementu poza zakresem (%lld)", n); return m.d[i]; }
template <class A> static inline auto& ax_el(const A& a, int64_t i) { if (i < 0) i += a.n; if ((uint64_t)i >= (uint64_t)a.n) ax_throw(2, "indeks listy poza zakresem"); return a.p[i]; }
#else
static inline double& ax_at2(const AxMat& m, int64_t i, int64_t j) { if (i < 0) i += m.r; if (j < 0) j += m.c; return m.d[i * m.c + j]; }
static inline double& ax_at1(const AxMat& m, int64_t i) { if (i < 0) i += m.r * m.c; return m.d[i]; }
template <class A> static inline auto& ax_el(const A& a, int64_t i) { if (i < 0) i += a.n; return a.p[i]; }
#endif
#ifndef AX_NOCHECK
static inline int64_t ax_dim(int64_t d, int64_t s, int64_t i) { const int64_t k = i < 0 ? i + d : i; if ((uint64_t)k >= (uint64_t)d) ax_throw(2, "indeks tensora poza zakresem (rozmiar wymiaru: %lld)", d); return k * s; }
#else
static inline int64_t ax_dim(int64_t d, int64_t s, int64_t i) { return (i < 0 ? i + d : i) * s; }
#endif
template <class T> static inline T& ax_at(const AxTen<T, 1>& a, int64_t i) { return a.p[ax_dim(a.d[0], a.s[0], i)]; }
template <class T> static inline T& ax_at(const AxTen<T, 2>& a, int64_t i, int64_t j) { return a.p[ax_dim(a.d[0], a.s[0], i) + ax_dim(a.d[1], a.s[1], j)]; }
template <class T> static inline T& ax_at(const AxTen<T, 3>& a, int64_t i, int64_t j, int64_t k) { return a.p[ax_dim(a.d[0], a.s[0], i) + ax_dim(a.d[1], a.s[1], j) + ax_dim(a.d[2], a.s[2], k)]; }
template <class T> static inline T& ax_at(const AxTen<T, 4>& a, int64_t i, int64_t j, int64_t k, int64_t l) { return a.p[ax_dim(a.d[0], a.s[0], i) + ax_dim(a.d[1], a.s[1], j) + ax_dim(a.d[2], a.s[2], k) + ax_dim(a.d[3], a.s[3], l)]; }
static inline int64_t ax_len(const AxMat& m) { return (m.r == 1 || m.c == 1) ? m.r * m.c : m.r; }
static inline AxMat ax_newmat(AxCtx* ctx, int64_t r, int64_t c, double fill) { if (r < 0 || c < 0) ax_throw(3, "wymiary nie mogą być ujemne"); AxMat m; m.h = nullptr; ctx->mat_new(ctx, r, c, fill, &m); if (!m.h) ax_throw(6, "nie można utworzyć macierzy"); return m; }
#ifdef AX_PARALLEL
static inline int ax_nthreads(int64_t n) { unsigned h = std::thread::hardware_concurrency(); if (h == 0) h = 1; int64_t t = (int64_t)h < n ? (int64_t)h : n; return (int)(t < 1 ? 1 : t); }
template <class F> static void ax_parfor(int64_t n, int T, F&& body) {
    if (T <= 1 || n < 2) { body((int64_t)0, n, 0); return; }
    AxErr err; err.kind = 0; err.msg[0] = 0;
    std::atomic<bool> failed{false};
    auto run = [&](int64_t k0, int64_t k1, int tid) {
        try { body(k0, k1, tid); }
        catch (AxErr& e) { if (!failed.exchange(true)) err = e; }
        catch (...) { if (!failed.exchange(true)) { err.kind = 6; snprintf(err.msg, sizeof err.msg, "błąd w wątku parallel for"); } }
    };
    int64_t chunk = (n + T - 1) / T;
    std::vector<std::thread> th;
    for (int t = 1; t < T; t++) { int64_t k0 = t * chunk, k1 = k0 + chunk < n ? k0 + chunk : n; if (k0 >= k1) break; th.emplace_back(run, k0, k1, t); }
    run(0, chunk < n ? chunk : n, 0);
    for (auto& x : th) x.join();
    if (failed) throw err;
}
#endif
#define AX_TRY try {
#define AX_CATCH } catch (AxErr& e) { ctx->err = e.kind; memcpy(ctx->msg, e.msg, sizeof e.msg); return e.kind; } catch (...) { ctx->err = 6; snprintf(ctx->msg, sizeof ctx->msg, "nieznany błąd w kodzie natywnym"); return 6; }
)AXP";

const char* errorClass(int kind) {
    switch (kind) {
        case 1: return "ZeroDivisionError";
        case 2: return "IndexError";
        case 3: return "ValueError";
        case 4: return "OverflowError";
        case 5: return "TypeError";
        case 7: return "AssertionError";
        default: return "RuntimeError";
    }
}
int errorKind(const std::string& cls) {
    for (int k = 1; k <= 7; k++) if (cls == errorClass(k) && k != 6) return k;
    if (cls == "RuntimeError" || cls == "Exception") return 6;
    return 0;
}

// ======================================================================= typy
// F32 i bufory występują tylko w kernelach @cuda (w kodzie @jit f32 to double zaokrąglany przy zapisie)
enum class JT : uint8_t { None, Void, Bool, I64, F32, F64, Mat, ArrF, ArrI, BufF32, BufF64, BufI32, BufI64, BufU8,
                          Ten0 = 16 /* tensor: Ten0 + typ * 4 + wymiary - 1; typ: f32, f64, i32, i64, u8, bool */, TenEnd = 40 };

struct Rng { bool on = false; int64_t lo = 0, hi = 0; std::string name; bool f32 = false; };

struct NotCompilable { std::string why; int line; };
[[noreturn]] void nope(Node* at, const std::string& why) { throw NotCompilable{why, at ? at->line : 0}; }

bool isNum(JT t) { return t == JT::Bool || t == JT::I64 || t == JT::F32 || t == JT::F64; }
bool isFlt(JT t) { return t == JT::F32 || t == JT::F64; }
bool isBuf(JT t) { return t >= JT::BufF32 && t <= JT::BufU8; }
bool isTen(JT t) { return t >= JT::Ten0; }
int tenRank(JT t) { return ((int)t - (int)JT::Ten0) % 4 + 1; }
int tenElem(JT t) { return ((int)t - (int)JT::Ten0) / 4; }
// typ elementu w wyrażeniach; f32 poza kernelem to double (wartość jest zaokrąglana przy zapisie)
JT tenElemType(JT t, bool gpu) { const int e = tenElem(t); return e == 0 ? (gpu ? JT::F32 : JT::F64) : e == 1 ? JT::F64 : e == 5 ? JT::Bool : JT::I64; }
JT bufElem(JT t) { return t == JT::BufF32 ? JT::F32 : t == JT::BufF64 ? JT::F64 : JT::I64; }
const char* ctype(JT t) {
    if (isTen(t)) {
        static std::string names[24];
        static const char* el[] = {"float", "double", "int", "int64_t", "unsigned char", "bool"};
        std::string& s = names[(int)t - (int)JT::Ten0];
        if (s.empty()) s = std::string("AxTen<") + el[tenElem(t)] + ", " + std::to_string(tenRank(t)) + ">";
        return s.c_str();
    }
    switch (t) {
        case JT::Void: return "void";
        case JT::Bool: return "bool";
        case JT::I64: return "int64_t";
        case JT::F64: return "double";
        case JT::Mat: return "AxMat";
        case JT::ArrF: return "AxArrF";
        case JT::ArrI: return "AxArrI";
        case JT::F32: return "float";
        case JT::BufF32: return "AxBuf<float>";
        case JT::BufF64: return "AxBuf<double>";
        case JT::BufI32: return "AxBuf<int>";
        case JT::BufI64: return "AxBuf<int64_t>";
        case JT::BufU8: return "AxBuf<unsigned char>";
        default: return "void";
    }
}
char sigChar(JT t) { return isTen(t) ? (char)('\x80' + ((int)t - (int)JT::Ten0)) : "?vbigfmFI01234"[(int)t]; }

// tensor<T, d1, ..., dn>: od 1 do 4 wymiarów; ich rozmiary sprawdza interpreter przy przekazaniu argumentu
bool tensorType(TypeNode* t, JT& jt) {
    static const std::map<std::string, int> el = {{"f32", 0}, {"f64", 1}, {"float", 1}, {"i32", 2}, {"i64", 3}, {"int", 3}, {"u8", 4}, {"bool", 5}};
    if (t->name != "tensor" || t->args.size() < 2 || t->args.size() > 5 || !t->args[0]->alts.empty() || t->args[0]->optional) return false;
    auto it = el.find(t->args[0]->name);
    if (it == el.end()) return false;
    jt = (JT)((int)JT::Ten0 + it->second * 4 + (int)t->args.size() - 2);
    return true;
}
bool typeFromNode(TypeNode* t, JT& jt, Rng& rg) {
    if (!t || !t->alts.empty() || t->optional) return false;
    const std::string& n = t->name;
    if (n == "tensor") return tensorType(t, jt);
    if (n == "int" || n == "i64" || n == "isize") { jt = JT::I64; return true; }
    static const struct { const char* n; int64_t lo, hi; } ints[] = {
        {"i8", -128, 127}, {"i16", -32768, 32767}, {"i32", INT32_MIN, INT32_MAX}, {"u8", 0, 255}, {"u16", 0, 65535},
        {"u32", 0, UINT32_MAX}, {"u64", 0, INT64_MAX}, {"usize", 0, INT64_MAX}};
    for (auto& x : ints) if (n == x.n) { jt = JT::I64; rg.on = true; rg.lo = x.lo; rg.hi = x.hi; rg.name = x.n; return true; }
    if (n == "f64" || n == "float") { jt = JT::F64; return true; }
    if (n == "f32") { jt = JT::F64; rg.f32 = true; return true; }
    if (n == "bool") { jt = JT::Bool; return true; }
    if (n == "Matrix") { jt = JT::Mat; return true; }
    if ((n == "List" || n == "list") && t->args.size() == 1) {
        JT e = JT::None;
        Rng r2;
        if (!typeFromNode(t->args[0], e, r2) || r2.on || r2.f32) return false;
        if (e == JT::F64) { jt = JT::ArrF; return true; }
        if (e == JT::I64) { jt = JT::ArrI; return true; }
    }
    return false;
}

JT bufType(const std::string& elem) {
    if (elem == "f32") return JT::BufF32;
    if (elem == "f64" || elem == "float") return JT::BufF64;
    if (elem == "i32") return JT::BufI32;
    if (elem == "i64" || elem == "int") return JT::BufI64;
    if (elem == "u8") return JT::BufU8;
    return JT::None;
}
// typy dozwolone w kernelu: liczby, bool i buffer<T>
bool gpuType(TypeNode* t, JT& jt, Rng& rg) {
    if (!t || !t->alts.empty() || t->optional) return false;
    if (t->name == "f32") { jt = JT::F32; return true; }
    if (t->name == "buffer") {
        if (t->args.size() != 1 || !t->args[0]->alts.empty() || t->args[0]->optional) return false;
        jt = bufType(t->args[0]->name);
        return jt != JT::None;
    }
    return typeFromNode(t, jt, rg) && (isNum(jt) || isTen(jt));
}

std::string sanitize(const std::string& s) {
    std::string o;
    static const char* hx = "0123456789abcdef";
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '_') o += (char)c;
        else { o += '_'; o += hx[c >> 4]; o += hx[c & 15]; }
    }
    return o;
}
std::string cstr(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '"') o += "\\\"";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '%') o += "%%";
        else o += c;
    }
    return o + "\"";
}
std::string flit(double v) {
    if (std::isnan(v)) return "std::nan(\"\")";
    if (std::isinf(v)) return v > 0 ? "HUGE_VAL" : "(-HUGE_VAL)";
    char b[40];
    std::snprintf(b, sizeof b, "%.17g", v);
    std::string s = b;
    if (s.find_first_of(".eE") == std::string::npos) s += ".0";
    return "(" + s + ")";
}
std::string ilit(int64_t v) {
    if (v == INT64_MIN) return "(-9223372036854775807LL - 1)";
    return "((int64_t)" + std::to_string(v) + "LL)";
}

// ======================================================================= jednostka kompilacji
struct LVar { std::string c; JT t = JT::None; Rng rg; bool fixed = false; int scopeDepth = 0; };
// weak: literał zmiennoprzecinkowy (w kernelu dopasowuje się do f32: x * 0.5 nie wymusza obliczeń f64)
struct Ex { std::string c; JT t = JT::None; bool intLit = false; int64_t lit = 0; bool weak = false; };

struct Fn {
    FuncDecl* d = nullptr;
    EnvRef closure;
    std::string cname;
    std::vector<JT> pt;
    std::vector<Rng> prg;
    JT ret = JT::None;
    Rng retRg;
    bool retFixed = false, forceInline = false, analyzed = false;
    std::map<std::pair<Node*, int>, std::unique_ptr<LVar>> vars;
    std::string body;
    std::set<Fn*> calls;
};
struct Global { EnvRef env; int name; JT t; };

struct JitEntry;
JitEntry* entryOf(const Value& v);
FunctionObj* entryFunction(JitEntry* e);

struct TU {
    Interp& I;
    std::vector<std::unique_ptr<Fn>> fns;
    std::map<std::string, Fn*> byKey;
    std::vector<Global> globals;
    bool changed = false, check = true, parallel = false, gpu = false;
    explicit TU(Interp& i) : I(i) {}

    bool typeOf(TypeNode* n, JT& t, Rng& rg) const { return gpu ? gpuType(n, t, rg) : typeFromNode(n, t, rg); }

    int globalIndex(const EnvRef& env, int name, JT t) {
        for (size_t i = 0; i < globals.size(); i++) if (globals[i].env == env && globals[i].name == name) return (int)i;
        globals.push_back(Global{env, name, t});
        return (int)globals.size() - 1;
    }

    Fn* instance(FuncDecl* d, const EnvRef& closure, const std::vector<JT>& args, Node* at) {
        if (d->isMethod) nope(at, "wywołanie metody '" + d->name + "'");
        if (d->isAsync || d->hasYield || d->noBody || !d->typeParams.empty()) nope(at, "funkcja '" + d->name + "' (async / generator / extern / generyczna)");
        if (!d->globals.empty() || !d->nonlocals.empty()) nope(at, "funkcja '" + d->name + "' zapisuje zmienne global / nonlocal");
        if (d->params.size() != args.size()) nope(at, "liczba argumentów funkcji '" + d->name + "'");
        std::vector<JT> pt;
        std::vector<Rng> prg;
        std::string key = std::to_string((uintptr_t)d) + ":";
        for (size_t i = 0; i < d->params.size(); i++) {
            const Param& p = d->params[i];
            if (p.kind != ParamKind::Normal || p.kwOnly) nope(at, "parametry *args / **kwargs / tylko nazwane w '" + d->name + "'");
            JT t = args[i];
            Rng rg;
            if (p.type) {
                if (!typeOf(p.type, t, rg)) nope(at, "typ parametru '" + nameOf(p.name) + "' funkcji '" + d->name + "'");
                JT a = args[i];
                bool ok = a == t || a == JT::None || (t == JT::F64 && a == JT::I64) || (gpu && isFlt(t) && isNum(a) && a != JT::Bool);
                if (!ok) nope(at, "typ argumentu '" + nameOf(p.name) + "' funkcji '" + d->name + "'");
            }
            if (t == JT::None || t == JT::Void) nope(at, "nieznany typ argumentu '" + nameOf(p.name) + "'");
            pt.push_back(t);
            prg.push_back(rg);
            key += sigChar(t);
        }
        auto it = byKey.find(key);
        if (it != byKey.end()) return it->second;
        auto f = std::make_unique<Fn>();
        f->d = d;
        f->closure = closure;
        f->pt = pt;
        f->prg = prg;
        f->cname = "f" + std::to_string(fns.size()) + "_" + sanitize(d->name);
        if (d->ret) {
            if (d->ret->name == "none") f->ret = JT::Void;
            else if (!typeOf(d->ret, f->ret, f->retRg)) nope(at, "typ wyniku funkcji '" + d->name + "'");
            f->retFixed = true;
        }
        for (Node* dec : d->decorators) {
            Node* n = dec->k == NK::Call ? dec->a : dec;
            if (n->k == NK::Name && nameOf(n->name) == "inline") f->forceInline = true;
        }
        Fn* raw = f.get();
        byKey[key] = raw;
        fns.push_back(std::move(f));
        changed = true;
        return raw;
    }
};

JT unify(JT a, JT b, Node* at);
JT unifyEx(const Ex& a, const Ex& b, Node* at) {         // literał nie podnosi f32 do f64
    if (a.t == JT::F32 && b.weak) return JT::F32;
    if (b.t == JT::F32 && a.weak) return JT::F32;
    return unify(a.t, b.t, at);
}
JT unify(JT a, JT b, Node* at) {
    if (a == JT::None) return b;
    if (b == JT::None || a == b) return a;
    if (isNum(a) && isNum(b)) return (JT)std::max((int)a, (int)b);
    nope(at, "niezgodne typy wartości (jedna zmienna musi mieć jeden typ)");
}

// ======================================================================= generator kodu funkcji
struct Gen {
    TU& tu;
    Fn& fn;
    bool dry;
    std::string out;
    int ind = 1, tmp = 0;
    std::vector<std::unordered_map<int, LVar*>> scopes;
    int parDepth = -1;                       // głębokość zasięgu, od której zaczyna się ciało parallel for
    std::set<LVar*> reductions;
    int loopDepth = 0, parLoopDepth = -1;

    Gen(TU& t, Fn& f, bool d) : tu(t), fn(f), dry(d) {}

    void line(const std::string& s) { if (!dry) { out.append((size_t)ind * 4, ' '); out += s; out += '\n'; } }
    std::string fresh(const char* p) { return std::string(p) + std::to_string(tmp++); }

    LVar* lookup(int name) {
        for (size_t i = scopes.size(); i-- > 0;) { auto it = scopes[i].find(name); if (it != scopes[i].end()) return it->second; }
        return nullptr;
    }
    LVar* declare(Node* site, int name) {
        auto& slot = fn.vars[{site, name}];
        if (!slot) {
            slot = std::make_unique<LVar>();
            slot->c = "v_" + sanitize(nameOf(name)) + "_" + std::to_string(fn.vars.size());
        }
        slot->scopeDepth = (int)scopes.size() - 1;
        scopes.back()[name] = slot.get();
        return slot.get();
    }

    Ex conv(Ex e, JT to, Node* at) {
        if (e.t == to || e.t == JT::None) { e.t = to; return e; }
        if (to == JT::F64 && (e.t == JT::I64 || e.t == JT::Bool || e.t == JT::F32)) return Ex{"(double)(" + e.c + ")", JT::F64};
        if (to == JT::F32 && isNum(e.t)) return Ex{"(float)(" + e.c + ")", JT::F32};
        if (to == JT::I64 && e.t == JT::Bool) return Ex{"(int64_t)(" + e.c + ")", JT::I64};
        nope(at, std::string("niejawna konwersja ") + ctype(e.t) + " -> " + ctype(to));
    }
    std::string truthy(const Ex& e, Node* at) {
        if (e.t == JT::Bool || e.t == JT::None) return e.c;
        if (e.t == JT::I64 || isFlt(e.t)) return "(" + e.c + " != 0)";
        nope(at, "wartość logiczna macierzy / listy");
    }
    std::string withRange(const std::string& c, JT t, const Rng& rg) {
        if (rg.on && t == JT::I64) return "ax_rng(" + c + ", " + ilit(rg.lo) + ", " + ilit(rg.hi) + ", \"" + rg.name + "\")";
        if (rg.f32 && t == JT::F64) return "(double)(float)(" + c + ")";
        return c;
    }

    // ---- nazwy spoza funkcji: zmienne modułu przekazywane przy każdym wywołaniu (tablica G)
    bool findOuter(int name, EnvRef& where, Value& v) {
        for (EnvRef e = fn.closure; e; e = e->parent)
            if (auto* var = e->find(name)) { where = e; v = var->v; return true; }
        return false;
    }
    Ex nameRef(Node* e) {
        if (LVar* v = lookup(e->name)) return Ex{v->c, v->t};
        EnvRef where;
        Value v;
        if (!findOuter(e->name, where, v)) nope(e, "nazwa '" + nameOf(e->name) + "' nie jest zdefiniowana");
        JT t;
        if (v.isBool()) t = JT::Bool;
        else if (v.isInt()) t = JT::I64;
        else if (v.isFloat()) t = JT::F64;
        else if (isKind(v, Kind::Matrix)) t = JT::Mat;
        else if (tu.gpu) nope(e, "zmienna zewnętrzna '" + nameOf(e->name) + "' typu " + tu.I.typeName(v) + " — przekaż ją jako parametr kernela");
        else nope(e, "zmienna zewnętrzna '" + nameOf(e->name) + "' typu " + tu.I.typeName(v));
        int idx = tu.globalIndex(where, e->name, t);
        if (tu.gpu && t == JT::Mat) nope(e, "macierz '" + nameOf(e->name) + "' — przekaż dane jako parametr buffer<T>");
        const char* field = t == JT::F64 ? ".f" : t == JT::Mat ? ".m" : ".i";
        std::string c = "G[" + std::to_string(idx) + "]" + field;
        if (t == JT::Bool) c = "(" + c + " != 0)";
        return Ex{c, t};
    }

    // ---- wyrażenia
    static int pow2(int64_t v) {       // wykładnik potęgi dwójki albo -1
        if (v <= 0 || (v & (v - 1))) return -1;
        int k = 0;
        while ((int64_t(1) << k) < v) k++;
        return k;
    }
    Ex arith(int op, Ex a, Ex b, Node* at) {
        if (a.t == JT::None || b.t == JT::None) return Ex{"0", JT::None};
        if (!isNum(a.t) || !isNum(b.t)) nope(at, std::string("operator '") + opName(op) + "' na macierzach / listach (w @jit tylko na liczbach)");
        const bool fl = isFlt(a.t) || isFlt(b.t);
        const bool f32 = (a.t == JT::F32 || b.t == JT::F32) && (a.t != JT::F64 || a.weak) && (b.t != JT::F64 || b.weak);
        const JT R = f32 ? JT::F32 : JT::F64;
        const bool weak = fl && !f32 && (a.weak || a.intLit) && (b.weak || b.intLit);
        auto Fl = [&](const std::string& c) { Ex x{c, R}; x.weak = weak; return x; };
        auto I = [&](const Ex& x) { return x.t == JT::Bool ? "(int64_t)(" + x.c + ")" : x.c; };
        auto D = [&](const Ex& x) { return x.t == R ? x.c : (f32 ? "(float)(" : "(double)(") + x.c + ")"; };
        switch (op) {
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_EMUL: {
                const char* o = op == OP_ADD ? " + " : op == OP_SUB ? " - " : " * ";
                if (fl) return Fl("(" + D(a) + o + D(b) + ")");
                return Ex{"(" + I(a) + o + I(b) + ")", JT::I64};
            }
            case OP_DIV: case OP_EDIV: return Fl("ax_div(" + D(a) + ", " + D(b) + ")");
            case OP_FLOORDIV:
                if (fl) return Fl("ax_ffloordiv(" + D(a) + ", " + D(b) + ")");
                if (b.intLit && b.lit > 0) return Ex{pow2(b.lit) >= 0 ? "(" + I(a) + " >> " + std::to_string(pow2(b.lit)) + ")" : "ax_floordiv_p(" + I(a) + ", " + b.c + ")", JT::I64};
                return Ex{"ax_floordiv(" + I(a) + ", " + I(b) + ")", JT::I64};
            case OP_MOD:
                if (fl) return Fl("ax_fmod(" + D(a) + ", " + D(b) + ")");
                if (b.intLit && b.lit > 0) return Ex{pow2(b.lit) >= 0 ? "(" + I(a) + " & " + ilit(b.lit - 1) + ")" : "ax_mod_p(" + I(a) + ", " + b.c + ")", JT::I64};
                return Ex{"ax_mod(" + I(a) + ", " + I(b) + ")", JT::I64};
            case OP_POW: case OP_EPOW:
                if (!fl) {
                    if (b.intLit && b.lit < 0) return Ex{"std::pow(" + D(a) + ", " + D(b) + ")", JT::F64};
                    if (b.intLit && b.lit == 2) return Ex{"(" + I(a) + " * " + I(a) + ")", JT::I64};
                    return Ex{"ax_ipow(" + I(a) + ", " + I(b) + ")", JT::I64};
                }
                if (b.intLit && b.lit == 2 && a.c.size() < 24) return Fl("(" + D(a) + " * " + D(a) + ")");
                return Fl("std::pow(" + D(a) + ", " + D(b) + ")");
            case OP_BAND: case OP_BOR: case OP_BXOR:
                if (fl) nope(at, "operator bitowy na liczbach zmiennoprzecinkowych");
                return Ex{"(" + I(a) + (op == OP_BAND ? " & " : op == OP_BOR ? " | " : " ^ ") + I(b) + ")", JT::I64};
            case OP_SHL: case OP_SHR:
                if (fl) nope(at, "przesunięcie bitowe liczb zmiennoprzecinkowych");
                return Ex{std::string(op == OP_SHL ? "ax_shl(" : "ax_shr(") + I(a) + ", " + I(b) + ")", JT::I64};
            case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
                const char* o = op == OP_EQ ? " == " : op == OP_NE ? " != " : op == OP_LT ? " < " : op == OP_LE ? " <= " : op == OP_GT ? " > " : " >= ";
                if (fl) return Ex{"(" + D(a) + o + D(b) + ")", JT::Bool};
                return Ex{"(" + I(a) + o + I(b) + ")", JT::Bool};
            }
            default: nope(at, std::string("operator '") + opName(op) + "'");
        }
    }

    Value resolveCallee(Node* cal) {
        if (cal->k == NK::Name) {
            if (lookup(cal->name)) nope(cal, "wywołanie zmiennej lokalnej '" + nameOf(cal->name) + "'");
            EnvRef where;
            Value v;
            if (!findOuter(cal->name, where, v)) nope(cal, "nazwa '" + nameOf(cal->name) + "' nie jest zdefiniowana");
            return v;
        }
        if (cal->k == NK::Attr && !cal->flag && cal->a->k == NK::Name && !lookup(cal->a->name)) {
            EnvRef where;
            Value m;
            if (findOuter(cal->a->name, where, m) && isKind(m, Kind::Module)) {
                auto* mod = as<ModuleObj>(m);
                auto it = mod->natives.find(cal->name);
                if (it != mod->natives.end()) return it->second;
                if (mod->env) if (auto* var = mod->env->find(cal->name)) return var->v;
            }
        }
        nope(cal, "wywołanie tego rodzaju (metoda obiektu / wyrażenie)");
    }

    // ---- kernele: funkcje modułu gpu
    int64_t constInt(const std::string& s, Node* at) {
        if (!s.empty() && s.find_first_not_of("0123456789") == std::string::npos && s.size() < 10) return std::stoll(s);
        EnvRef where;
        Value v;
        if (!findOuter(intern(s), where, v) || !v.isInt()) nope(at, "rozmiar gpu.shared musi być stałą całkowitą");
        return v.i;
    }
    Ex shared(Node* e) {              // gpu.shared<f32, 256>(): pamięć wspólna wątków jednego bloku
        auto& ta = e->a->type->args;
        JT t = ta.size() == 2 && ta[0]->alts.empty() ? bufType(ta[0]->name) : JT::None;
        if (t == JT::None || !e->list.empty()) nope(e, "gpu.shared<T, N>() — T: f32, f64, i32, i64, u8; N: stała");
        int64_t n = constInt(ta[1]->name, e);
        if (n < 1 || n > 65536) nope(e, "rozmiar gpu.shared (od 1 do 65536)");
        std::string s = fresh("sh"), el = std::string(ctype(t)).substr(6);
        el.pop_back();
        line("static __shared__ " + el + " " + s + "[" + std::to_string(n) + "];");
        return Ex{std::string(ctype(t)) + "{" + s + ", " + std::to_string(n) + "}", t};
    }
    Ex gpuCall(const std::string& n, const std::vector<Node*>& argn, Node* e) {
        if (n == "sync_threads") { if (!argn.empty()) nope(e, "argumenty gpu.sync_threads()"); return Ex{"__syncthreads()", JT::Void}; }
        if (n == "global_id" || n == "local_id" || n == "block_id" || n == "block_size" || n == "grid_size") {
            int64_t d = 0;
            if (argn.size() > 1 || (argn.size() == 1 && argn[0]->k != NK::Int)) nope(e, "gpu." + n + "(): wymiar musi być literałem 0, 1 lub 2");
            if (argn.size() == 1) d = argn[0]->ival;
            if (d < 0 || d > 2) nope(e, "gpu." + n + "(): wymiar musi być literałem 0, 1 lub 2");
            std::string x(1, "xyz"[d]);
            if (n == "global_id") return Ex{"((int64_t)blockIdx." + x + " * blockDim." + x + " + threadIdx." + x + ")", JT::I64};
            const char* v = n == "local_id" ? "threadIdx." : n == "block_id" ? "blockIdx." : n == "block_size" ? "blockDim." : "gridDim.";
            return Ex{"((int64_t)" + (v + x) + ")", JT::I64};
        }
        if (n == "atomic_add" || n == "atomic_min" || n == "atomic_max") {
            if (argn.size() != 3) nope(e, "gpu." + n + "(bufor, indeks, wartość)");
            Ex b = expr(argn[0]), i = conv(expr(argn[1]), JT::I64, e), v = expr(argn[2]);
            if (b.t == JT::None || v.t == JT::None) return Ex{"0", JT::None};
            const bool ten = isTen(b.t) && tenRank(b.t) == 1 && tenElem(b.t) < 4;
            if (ten) b.t = (JT)((int)JT::BufF32 + tenElem(b.t));
            if (!isBuf(b.t) || b.t == JT::BufU8) nope(e, "gpu." + n + "() działa na buforach i jednowymiarowych tensorach f32, f64, i32 i i64");
            JT et = bufElem(b.t);
            std::string val = conv(v, et, e).c;
            if (b.t == JT::BufI32) val = "(int)ax_rng(" + val + ", " + ilit(INT32_MIN) + ", " + ilit(INT32_MAX) + ", \"i32\")";
            std::string c = "ax_" + n + "(&ax_el(" + b.c + ", " + i.c + "), " + val + ")";
            return Ex{b.t == JT::BufI32 ? "(int64_t)" + c : c, et};
        }
        nope(e, "funkcja gpu." + n + "()");
    }

    Ex call(Node* e) {
        if (e->a->k == NK::GenericInst) {
            Node* c = e->a->a;
            if (tu.gpu && c->k == NK::Attr && c->a->k == NK::Name && nameOf(c->a->name) == "gpu" && !lookup(c->a->name) && nameOf(c->name) == "shared") return shared(e);
            nope(e, "wywołanie z argumentami typu");
        }
        if (tu.gpu && e->a->k == NK::Name && nameOf(e->a->name) == "f32" && !lookup(e->a->name)) {
            if (e->list.size() != 1 || e->list[0]->k != NK::ArgPos) nope(e, "argumenty f32()");
            return conv(expr(e->list[0]->a), JT::F32, e);
        }
        Value fv = resolveCallee(e->a);
        std::vector<Node*> argn;
        for (Node* a : e->list) {
            if (a->k != NK::ArgPos) nope(e, "argumenty nazwane / rozpakowywane w @jit");
            argn.push_back(a->a);
        }
        std::string name;
        if (isKind(fv, Kind::Class)) name = as<ClassObj>(fv)->name;
        else if (isKind(fv, Kind::Builtin)) {
            if (FunctionObj* cf = cudaFunction(fv)) {
                if (!tu.gpu) nope(e, "wywołanie funkcji @cuda '" + cf->decl->name + "' (kernel uruchamia się przez cuda.launch)");
                return userCall(cf, argn, e);
            }
            if (JitEntry* je = entryOf(fv)) return userCall(entryFunction(je), argn, e);
            name = as<BuiltinObj>(fv)->name;
            if (name.compare(0, 4, "gpu.") == 0) {
                if (!tu.gpu) nope(e, name + "() poza kernelem @cuda");
                return gpuCall(name.substr(4), argn, e);
            }
        } else if (isKind(fv, Kind::Function)) return userCall(as<FunctionObj>(fv), argn, e);
        else nope(e, "wywołanie obiektu typu " + tu.I.typeName(fv));
        return intrinsic(name, argn, e);
    }

    Ex userCall(FunctionObj* f, const std::vector<Node*>& argn, Node* e) {
        if (!f->overloads.empty()) nope(e, "wywołanie funkcji przeciążonej '" + f->decl->name + "'");
        std::vector<Ex> args;
        std::vector<JT> types;
        for (Node* a : argn) { args.push_back(expr(a)); types.push_back(args.back().t); }
        for (JT t : types) if (t == JT::None) return Ex{"0", JT::None};   // typy jeszcze nieustalone (kolejne przejście)
        Fn* callee = tu.instance(f->decl, f->closure, types, e);
        fn.calls.insert(callee);
        std::string c = callee->cname + "(ctx, G";
        for (size_t i = 0; i < args.size(); i++) c += ", " + conv(args[i], callee->pt[i], e).c;
        c += ")";
        return Ex{c, callee->ret == JT::None ? JT::None : callee->ret};
    }

    Ex intrinsic(const std::string& n, const std::vector<Node*>& argn, Node* e) {
        auto need = [&](size_t lo, size_t hi) { if (argn.size() < lo || argn.size() > hi) nope(e, "liczba argumentów " + n + "()"); };
        auto num = [&](size_t i) { Ex x = expr(argn[i]); if (x.t != JT::None && !isNum(x.t)) nope(e, "argument " + n + "() musi być liczbą"); return x; };
        auto D = [&](const Ex& x) { return x.t == JT::F64 || x.t == JT::F32 ? x.c : "(double)(" + x.c + ")"; };
        auto FT = [](const Ex& x) { return x.t == JT::F32 ? JT::F32 : JT::F64; };       // sqrt(f32) -> f32
        static const std::map<std::string, const char*> f1 = {
            {"sqrt", "ax_sqrt"}, {"sin", "std::sin"}, {"cos", "std::cos"}, {"tan", "std::tan"}, {"asin", "std::asin"}, {"acos", "std::acos"},
            {"atan", "std::atan"}, {"sinh", "std::sinh"}, {"cosh", "std::cosh"}, {"tanh", "std::tanh"}, {"exp", "std::exp"},
            {"log10", "ax_log10"}, {"log2", "ax_log2"}, {"fabs", "std::fabs"}};
        auto it = f1.find(n);
        if (it != f1.end()) { need(1, 1); Ex x = num(0); return Ex{std::string(it->second) + "(" + D(x) + ")", FT(x)}; }
        if (n == "log") {
            need(1, 2);
            Ex x = num(0);
            if (argn.size() == 2) { Ex b = num(1); return arith(OP_DIV, Ex{"ax_log(" + D(x) + ")", FT(x)}, Ex{"ax_log(" + D(b) + ")", FT(b)}, e); }
            return Ex{"ax_log(" + D(x) + ")", FT(x)};
        }
        if (n == "floor" || n == "ceil" || n == "trunc") {
            need(1, 1);
            Ex x = num(0);
            if (!isFlt(x.t)) return conv(x, JT::I64, e);
            return Ex{"ax_f2i(std::" + n + "(" + x.c + "))", JT::I64};
        }
        if (n == "isnan" || n == "isinf" || n == "isfinite") { need(1, 1); Ex x = num(0); return Ex{"std::" + n + "(" + D(x) + ")", JT::Bool}; }
        if (n == "degrees") { need(1, 1); Ex x = num(0); return Ex{"(" + D(x) + " * 180.0 / 3.14159265358979323846)", JT::F64}; }
        if (n == "radians") { need(1, 1); Ex x = num(0); return Ex{"(" + D(x) + " * 3.14159265358979323846 / 180.0)", JT::F64}; }
        if (n == "atan2" || n == "hypot" || n == "pow") { need(2, 2); Ex a = num(0), b = num(1);
            if (a.t != JT::None && b.t != JT::None && isFlt(unifyEx(a, b, e))) { JT t = unifyEx(a, b, e); return Ex{"std::" + n + "(" + conv(a, t, e).c + ", " + conv(b, t, e).c + ")", t}; }
            return Ex{"std::" + n + "(" + D(a) + ", " + D(b) + ")", JT::F64};
        }
        if (n == "abs") {
            need(1, 1);
            Ex x = num(0);
            if (isFlt(x.t)) return Ex{"std::fabs(" + x.c + ")", x.t};
            std::string t = fresh("t");
            return Ex{"([&]{ int64_t " + t + " = " + conv(x, JT::I64, e).c + "; return " + t + " < 0 ? -" + t + " : " + t + "; }())", x.t == JT::None ? JT::None : JT::I64};
        }
        if (n == "min" || n == "max") {
            if (argn.size() < 2) nope(e, n + "() w @jit wymaga co najmniej dwóch liczb");
            Ex acc = num(0);
            for (size_t i = 1; i < argn.size(); i++) {
                Ex b = num(i);
                if (acc.t == JT::None || b.t == JT::None) { acc.t = JT::None; continue; }
                JT t = acc.t == JT::Bool && b.t == JT::Bool ? JT::I64 : unifyEx(acc, b, e);
                std::string x = fresh("t"), y = fresh("t");
                acc = Ex{"([&]{ " + std::string(ctype(t)) + " " + x + " = " + conv(acc, t, e).c + ", " + y + " = " + conv(b, t, e).c + "; return " + y +
                         (n == "min" ? " < " : " > ") + x + " ? " + y + " : " + x + "; }())", t};
            }
            return acc;
        }
        if (n == "int") {
            need(1, 1);
            Ex x = num(0);
            if (isFlt(x.t)) return Ex{"ax_f2i(std::trunc(" + x.c + "))", JT::I64};
            return conv(x, JT::I64, e);
        }
        if (n == "float") { need(1, 1); Ex x = num(0); return x.t == JT::None ? x : conv(x, JT::F64, e); }
        if (n == "bool") { need(1, 1); Ex x = num(0); return x.t == JT::None ? x : Ex{truthy(x, e), JT::Bool}; }
        if (n == "len") {
            need(1, 1);
            Ex x = expr(argn[0]);
            if (x.t == JT::Mat) return Ex{"ax_len(" + x.c + ")", JT::I64};
            if (x.t == JT::ArrF || x.t == JT::ArrI || isBuf(x.t)) return Ex{x.c + ".n", JT::I64};
            if (isTen(x.t)) return Ex{x.c + ".d[0]", JT::I64};
            if (x.t == JT::None) return Ex{"0", JT::None};
            nope(e, "len() liczby");
        }
        if (n == "zeros" || n == "ones") {
            if (tu.gpu) nope(e, n + "(): kernel nie tworzy macierzy — bufor przekaż jako parametr");
            need(1, 2);
            if (parDepth >= 0) nope(e, n + "() wewnątrz parallel for");
            Ex r = conv(num(0), JT::I64, e);
            std::string fill = n == "ones" ? "1.0" : "0.0";
            if (argn.size() == 1) return Ex{"([&]{ const int64_t n_ = " + r.c + "; return ax_newmat(ctx, n_, n_, " + fill + "); }())", JT::Mat};
            Ex c = conv(num(1), JT::I64, e);
            return Ex{"ax_newmat(ctx, " + r.c + ", " + c.c + ", " + fill + ")", JT::Mat};
        }
        if (n == "assert") {
            need(1, 2);
            Ex c = expr(argn[0], true);
            std::string msg = "asercja nie powiodła się";
            if (argn.size() == 2) { if (argn[1]->k != NK::Str || argn[1]->flag) nope(e, "komunikat assert musi być literałem tekstowym"); msg = argn[1]->s; }
            return Ex{"((" + truthy(c, e) + ") ? (void)0 : ax_throw(7, " + cstr(msg) + "))", JT::Void};
        }
        nope(e, "funkcja '" + n + "' (w @jit dostępne: funkcje matematyczne, abs, min, max, len, int, float, zeros, ones, assert oraz funkcje typowane)");
    }

    Rng elemRg;                              // zakres elementu bufora z ostatniego index() (zapis do i32 / u8)
    Ex index(Node* e, bool asTarget = false) {
        if (!asTarget && e->a->k == NK::Attr && nameOf(e->a->name) == "shape" && e->list.size() == 1 && e->list[0]->k == NK::Int) {     // A.shape[0]
            Ex b = expr(e->a->a);
            if (b.t == JT::None) return Ex{"0", JT::None};
            const int64_t k = e->list[0]->ival;
            if (!isTen(b.t) || k < 0 || k >= tenRank(b.t)) nope(e, "shape[" + std::to_string(k) + "]");
            return Ex{b.c + ".d[" + std::to_string(k) + "]", JT::I64};
        }
        Ex base = expr(e->a);
        for (Node* k : e->list) if (k->k == NK::Slice) nope(e, "wycinki w @jit");
        if (base.t == JT::None) { for (Node* k : e->list) expr(k); return Ex{"0", JT::None}; }
        auto hf = hoisted.find(e);                  // indeks sprawdzony przed pętlą
        const std::string* hot = hf == hoisted.end() ? nullptr : &hf->second;
        if (base.t == JT::Mat) {
            if (hot) return Ex{*hot, JT::F64};
            if (e->list.size() == 2) {
                Ex i = conv(expr(e->list[0]), JT::I64, e), j = conv(expr(e->list[1]), JT::I64, e);
                return Ex{"ax_at2(" + base.c + ", " + i.c + ", " + j.c + ")", JT::F64};
            }
            if (e->list.size() == 1) { Ex i = conv(expr(e->list[0]), JT::I64, e); return Ex{"ax_at1(" + base.c + ", " + i.c + ")", JT::F64}; }
            nope(e, "macierz ma 2 wymiary");
        }
        if (base.t == JT::ArrF || base.t == JT::ArrI) {
            if (e->list.size() != 1) nope(e, "lista ma jeden indeks");
            if (hot) return Ex{*hot, base.t == JT::ArrF ? JT::F64 : JT::I64};
            Ex i = conv(expr(e->list[0]), JT::I64, e);
            return Ex{"ax_el(" + base.c + ", " + i.c + ")", base.t == JT::ArrF ? JT::F64 : JT::I64};
        }
        if (isBuf(base.t)) {
            if (e->list.size() != 1) nope(e, "bufor ma jeden indeks");
            Ex i = conv(expr(e->list[0]), JT::I64, e);
            std::string c = "ax_el(" + base.c + ", " + i.c + ")";
            JT el = bufElem(base.t);
            elemRg = Rng();
            if (base.t == JT::BufI32) { elemRg.on = true; elemRg.lo = INT32_MIN; elemRg.hi = INT32_MAX; elemRg.name = "i32"; }
            if (base.t == JT::BufU8) { elemRg.on = true; elemRg.lo = 0; elemRg.hi = 255; elemRg.name = "u8"; }
            return Ex{el == JT::I64 && !asTarget ? "(int64_t)" + c : c, el};
        }
        if (isTen(base.t)) {
            const int r = tenRank(base.t), te = tenElem(base.t);
            if ((int)e->list.size() != r) nope(e, "tensor ma " + std::to_string(r) + " wym. — w kodzie natywnym podaj wszystkie indeksy");
            std::string c = "ax_at(" + base.c;
            for (Node* k : e->list) c += ", " + conv(expr(k), JT::I64, e).c;
            c += ")";
            if (hot) c = *hot;
            elemRg = Rng();
            if (te == 2) { elemRg.on = true; elemRg.lo = INT32_MIN; elemRg.hi = INT32_MAX; elemRg.name = "i32"; }
            if (te == 4) { elemRg.on = true; elemRg.lo = 0; elemRg.hi = 255; elemRg.name = "u8"; }
            const JT el = tenElemType(base.t, tu.gpu);
            const bool cast = !asTarget && (el == JT::I64 || (te == 0 && !tu.gpu));
            return Ex{cast ? "(" + std::string(ctype(el)) + ")" + c : c, el};
        }
        nope(e, "indeksowanie liczby");
    }

    Ex expr(Node* e, bool cond = false) {
        Ex r = expr0(e, cond);
        if (!dry && r.t == JT::None) nope(e, "nie można ustalić typu wyrażenia");
        return r;
    }
    Ex expr0(Node* e, bool cond) {
        switch (e->k) {
            case NK::Int:
                if (e->s.compare(0, 4, "big:") == 0) nope(e, "liczba całkowita poza zakresem i64");
                return Ex{ilit(e->ival), JT::I64, true, e->ival};
            case NK::Float:
                if (e->s == "i") nope(e, "liczby zespolone w @jit");
                if (e->s == "f32" || e->s == "f16" || e->s == "bf16") return Ex{flit((double)(float)e->fval), tu.gpu && e->s == "f32" ? JT::F32 : JT::F64};
                { Ex x{flit(e->fval), JT::F64}; x.weak = tu.gpu; return x; }
            case NK::True: return Ex{"true", JT::Bool};
            case NK::False: return Ex{"false", JT::Bool};
            case NK::Name: return nameRef(e);
            case NK::Move: return nameRef(e->a);
            case NK::Unary: {
                Ex a = expr(e->a);
                if (a.t == JT::None) return a;
                if (!isNum(a.t)) nope(e, "operator jednoargumentowy na macierzy / liście");
                if (e->op == OP_NEG) return a.t == JT::Bool ? Ex{"(-(int64_t)(" + a.c + "))", JT::I64} : Ex{"(-" + a.c + ")", a.t, false, 0, a.weak};
                if (e->op == OP_POS) return a.t == JT::Bool ? conv(a, JT::I64, e) : a;
                if (isFlt(a.t)) nope(e, "operator '~' na liczbie zmiennoprzecinkowej");
                return Ex{"(~" + conv(a, JT::I64, e).c + ")", JT::I64};
            }
            case NK::Not: { Ex a = expr(e->a, true); return Ex{"(!" + truthy(a, e) + ")", JT::Bool}; }
            case NK::And: case NK::Or: {
                Ex a = expr(e->a, cond), b = expr(e->b, cond);
                if (!cond && !((a.t == JT::Bool || a.t == JT::None) && (b.t == JT::Bool || b.t == JT::None)))
                    nope(e, "'and' / 'or' na liczbach jako wartość (w @jit tylko w warunkach lub na wartościach bool)");
                return Ex{"(" + truthy(a, e) + (e->k == NK::And ? " && " : " || ") + truthy(b, e) + ")", JT::Bool};
            }
            case NK::Compare: {
                if (e->names.size() == 1) return arith(e->names[0], expr(e->list[0]), expr(e->list[1]), e);
                // łańcuch a < b < c: każdy operand obliczany raz
                std::string c = "([&]{ ";
                std::vector<Ex> ops;
                for (size_t i = 0; i < e->list.size(); i++) {
                    Ex x = expr(e->list[i]);
                    if (x.t == JT::None) return Ex{"false", JT::Bool};
                    std::string t = fresh("t");
                    c += std::string("const ") + ctype(x.t) + " " + t + " = " + x.c + "; ";
                    if (i > 0) c += "if (!" + arith(e->names[i - 1], ops.back(), Ex{t, x.t, false, 0, x.weak}, e).c + ") return false; ";
                    ops.push_back(Ex{t, x.t, false, 0, x.weak});
                }
                return Ex{c + "return true; }())", JT::Bool};
            }
            case NK::Binary: return arith(e->op, expr(e->a), expr(e->b), e);
            case NK::Ternary: {
                Ex c = expr(e->b, true), a = expr(e->a), b = expr(e->c);
                JT t = unifyEx(a, b, e);
                if (t == JT::None) return Ex{"0", JT::None};
                return Ex{"(" + truthy(c, e) + " ? " + conv(a, t, e).c + " : " + conv(b, t, e).c + ")", t};
            }
            case NK::Call: return call(e);
            case NK::Index: return index(e);
            case NK::Attr: {
                if (e->flag) nope(e, "operator '?.'");
                if (e->a->k == NK::Name && !lookup(e->a->name)) {   // stałe modułów: math.pi
                    EnvRef where;
                    Value m;
                    if (findOuter(e->a->name, where, m) && isKind(m, Kind::Module)) {
                        auto* mod = as<ModuleObj>(m);
                        auto it = mod->natives.find(e->name);
                        if (it != mod->natives.end() && it->second.isFloat()) return Ex{flit(it->second.f), JT::F64, false, 0, tu.gpu};
                        if (it != mod->natives.end() && it->second.isInt()) return Ex{ilit(it->second.i), JT::I64};
                        nope(e, "atrybut modułu '" + nameOf(e->name) + "'");
                    }
                }
                Ex b = expr(e->a);
                const std::string& an = nameOf(e->name);
                if (b.t == JT::Mat) {
                    if (an == "rows") return Ex{b.c + ".r", JT::I64};
                    if (an == "cols") return Ex{b.c + ".c", JT::I64};
                    if (an == "size") return Ex{"(" + b.c + ".r * " + b.c + ".c)", JT::I64};
                }
                if (b.t == JT::None) return Ex{"0", JT::None};
                if (isTen(b.t) && an == "len") return Ex{b.c + ".d[0]", JT::I64};
                if (isTen(b.t) && an == "size") {
                    std::string c = "(" + b.c + ".d[0]";
                    for (int k = 1; k < tenRank(b.t); k++) c += " * " + b.c + ".d[" + std::to_string(k) + "]";
                    return Ex{c + ")", JT::I64};
                }
                nope(e, "atrybut '" + an + "'");
            }
            default: break;
        }
        nope(e, "konstrukcja nieobsługiwana w kodzie natywnym (teksty, obiekty, kolekcje dynamiczne, lambdy...)");
    }

    // ---- instrukcje
    void assignName(Node* site, int name, Ex rhs, Node* at) {
        LVar* v = lookup(name);
        bool isNew = !v;
        if (!v) v = declare(site, name);
        else if (parDepth >= 0 && v->scopeDepth < parDepth && !reductions.count(v))
            nope(at, "zapis do zmiennej współdzielonej '" + nameOf(name) + "' w parallel for (użyj reduce(...) albo zapisu do elementu macierzy)");
        if (v->fixed) rhs = conv(rhs, v->t, at);
        else {
            JT nt = v->t == JT::F32 && rhs.weak ? JT::F32 : unify(v->t, rhs.t, at);
            if (nt != v->t) { v->t = nt; tu.changed = true; }
        }
        if (v->t == JT::None) { if (!dry) nope(at, "nie można ustalić typu zmiennej '" + nameOf(name) + "'"); return; }
        std::string val = withRange(conv(rhs, v->t, at).c, v->t, v->rg);
        line((isNew ? std::string(ctype(v->t)) + " " : std::string()) + v->c + " = " + val + ";");
    }

    std::string lvalue(Node* t, JT& elem) {
        elemRg = Rng();
        Ex x = index(t, true);
        elem = x.t;
        return x.c;
    }

    void assignTarget(Node* site, Node* t, Ex rhs) {
        if (t->k == NK::Name) { assignName(site, t->name, rhs, t); return; }
        if (t->k == NK::Index) {
            JT et;
            std::string lv = lvalue(t, et);
            if (et == JT::None || rhs.t == JT::None) return;
            line(lv + " = " + withRange(conv(rhs, et, t).c, et, elemRg) + ";");
            return;
        }
        nope(t, "cel przypisania (w @jit: zmienna albo element macierzy / listy)");
    }

    void block(Node* b, bool scoped = true) {
        if (scoped) scopes.emplace_back();
        for (Node* s : b->list) stmt(s);
        if (scoped) scopes.pop_back();
    }
    void braced(Node* b) { ind++; block(b); ind--; }

    struct LoopRange { bool isFloat = false, isArr = false; std::string lo, st, n, hi, arr, stride; JT elem = JT::I64; };
    LoopRange rangeOf(Node* it, Node* at) {
        LoopRange r;
        if (it->k == NK::Range) {
            Ex a = expr(it->a), b = expr(it->b);
            Ex s = it->c ? expr(it->c) : Ex{ilit(1), JT::I64, true, 1};
            if (!it->flag) nope(at, "zakres bez końca");
            for (auto* x : {&a, &b, &s}) if (x->t != JT::None && !isNum(x->t)) nope(at, "granice zakresu muszą być liczbami");
            std::string lo = fresh("lo"), st = fresh("st"), n = fresh("n");
            if (isFlt(a.t) || isFlt(b.t) || isFlt(s.t)) {
                std::string hi = fresh("hi");
                line("const double " + lo + " = " + conv(a, JT::F64, at).c + ", " + hi + " = " + conv(b, JT::F64, at).c + ", " + st + " = " + conv(s, JT::F64, at).c + ";");
                line("const int64_t " + n + " = ax_frange_n(" + lo + ", " + hi + ", " + st + ");");
                r.isFloat = true; r.hi = hi; r.elem = JT::F64;
            } else {
                line("const int64_t " + lo + " = " + conv(a, JT::I64, at).c + ", " + st + " = " + conv(s, JT::I64, at).c + ";");
                line("const int64_t " + n + " = ax_count_incl(" + lo + ", " + conv(b, JT::I64, at).c + ", " + st + ");");
            }
            r.lo = lo; r.st = st; r.n = n;
            return r;
        }
        if (it->k == NK::Call && it->a->k == NK::Name && nameOf(it->a->name) == "range" && !lookup(it->a->name)) {
            Value rv = resolveCallee(it->a);
            if (!isKind(rv, Kind::Class) || as<ClassObj>(rv)->name != "range") nope(at, "range przesłonięte przez inną nazwę");
            std::vector<Ex> as_;
            for (Node* a : it->list) { if (a->k != NK::ArgPos) nope(at, "argumenty range()"); as_.push_back(conv(expr(a->a), JT::I64, at)); }
            if (as_.empty() || as_.size() > 3) nope(at, "argumenty range()");
            std::string lo = fresh("lo"), st = fresh("st"), n = fresh("n");
            line("const int64_t " + lo + " = " + (as_.size() == 1 ? ilit(0) : as_[0].c) + ", " + st + " = " + (as_.size() == 3 ? as_[2].c : ilit(1)) + ";");
            line("const int64_t " + n + " = ax_count_excl(" + lo + ", " + (as_.size() == 1 ? as_[0].c : as_[1].c) + ", " + st + ");");
            r.lo = lo; r.st = st; r.n = n;
            return r;
        }
        Ex x = expr(it);
        if (x.t == JT::ArrF || x.t == JT::ArrI || isBuf(x.t)) {
            std::string a = fresh("arr");
            line(std::string("const ") + ctype(x.t) + " " + a + " = " + x.c + ";");
            r.isArr = true; r.arr = a; r.n = a + ".n"; r.elem = isBuf(x.t) ? bufElem(x.t) : x.t == JT::ArrF ? JT::F64 : JT::I64;
            return r;
        }
        if (isTen(x.t) && tenRank(x.t) == 1) {
            std::string a = fresh("arr");
            line(std::string("const ") + ctype(x.t) + " " + a + " = " + x.c + ";");
            r.isArr = true; r.arr = a; r.n = a + ".d[0]"; r.elem = tenElemType(x.t, tu.gpu); r.stride = " * " + a + ".s[0]";
            return r;
        }
        if (x.t == JT::None) { r.n = "0"; r.lo = "0"; r.st = "1"; r.elem = JT::None; return r; }
        nope(at, "pętla for po tym typie (w @jit: zakresy 'a to b', range(...) i listy liczb)");
    }
    std::string loopValue(const LoopRange& r, const std::string& k) {
        if (r.isArr) return r.arr + ".p[" + k + r.stride + "]";
        if (r.isFloat) return "ax_frange_x(" + r.lo + ", " + r.hi + ", " + r.st + ", " + k + ", " + r.n + ")";
        return "(" + r.lo + " + " + k + " * " + r.st + ")";
    }

    // ---- kontrola indeksów przed pętlą
    // Najbardziej wewnętrzna pętla po liczbach całkowitych powstaje w dwóch wersjach. Gdy pierwsza i ostatnia wartość
    // każdego indeksu postaci i, i + c, c mieści się w wymiarze, działa wersja bez kontroli, na gotowych wskaźnikach
    // (kompilator może ją zwektoryzować). W pozostałych przypadkach — także przy indeksach ujemnych — wersja z kontrolą.
    std::map<Node*, std::string> hoisted;
    struct BodyScan { std::set<int> assigned; std::vector<Node*> index; bool nested = false; };
    static void targets(Node* t, BodyScan& b) {
        if (!t) return;
        if (t->k == NK::Name) b.assigned.insert(t->name);
        for (Node* x : t->list) if (t->k != NK::Index) targets(x, b);
    }
    static void scan(Node* n, BodyScan& b) {
        if (!n) return;
        if (n->k == NK::For) b.nested = true;
        if (n->k == NK::Assign) for (Node* t : n->list) targets(t, b);
        if (n->k == NK::AugAssign) targets(n->a, b);
        if (n->k == NK::Decl || n->k == NK::Walrus) b.assigned.insert(n->name);
        if (n->k == NK::Index) b.index.push_back(n);
        for (Node* x : {n->a, n->b, n->c, n->d}) scan(x, b);
        for (Node* x : n->list) scan(x, b);
        for (Node* x : n->list2) scan(x, b);
    }
    // wyrażenie stałe w czasie pętli: liczby i niezmieniane zmienne lokalne
    bool invariant(Node* n, const BodyScan& b, int var, std::string& out) {
        if (n->k == NK::Int && n->s.empty()) { out = ilit(n->ival); return true; }
        if (n->k == NK::Name) {
            LVar* v = n->name == var || b.assigned.count(n->name) ? nullptr : lookup(n->name);
            if (!v || v->t != JT::I64) return false;
            out = v->c;
            return true;
        }
        if (n->k == NK::Unary && n->op == OP_NEG) { std::string x; if (!invariant(n->a, b, var, x)) return false; out = "(-" + x + ")"; return true; }
        if (n->k == NK::Binary && (n->op == OP_ADD || n->op == OP_SUB || n->op == OP_MUL)) {
            std::string x, y;
            if (!invariant(n->a, b, var, x) || !invariant(n->b, b, var, y)) return false;
            out = "(" + x + (n->op == OP_ADD ? " + " : n->op == OP_SUB ? " - " : " * ") + y + ")";
            return true;
        }
        return false;
    }
    struct Affine { bool var = false; std::string off; };        // [zmienna pętli +] off
    bool affine(Node* n, const BodyScan& b, int var, Affine& out) {
        auto isVar = [&](Node* x) { return x->k == NK::Name && x->name == var; };
        if (isVar(n)) { out.var = true; return true; }
        if (n->k == NK::Binary && (n->op == OP_ADD || n->op == OP_SUB)) {
            std::string c;
            if (isVar(n->a) && invariant(n->b, b, var, c)) { out.var = true; out.off = (n->op == OP_ADD ? " + " : " - ") + c; return true; }
            if (n->op == OP_ADD && isVar(n->b) && invariant(n->a, b, var, c)) { out.var = true; out.off = " + " + c; return true; }
        }
        return invariant(n, b, var, out.off);
    }
    struct Hoist { std::string guard; std::vector<std::string> pre; std::map<Node*, std::string> access; };
    // loopVar: nazwa zmiennej pętli w C++; first / last: jej skrajne wartości
    bool planHoist(Node* s, const std::string& loopVar, const std::string& first, const std::string& last, Hoist& h) {
        BodyScan b;
        scan(s->c, b);
        const int var = s->a->name;
        if (b.nested || b.index.empty() || b.assigned.count(var)) return false;
        std::set<std::string> guards;
        std::map<std::string, std::string> named;                 // wyrażenie sprzed pętli -> stała w C++
        auto name = [&](const char* prefix, const char* type, const std::string& e) {
            auto& n = named[e];
            if (n.empty()) { n = fresh(prefix); h.pre.push_back(std::string("const ") + type + " " + n + " = " + e + ";"); }
            return n;
        };
        for (Node* e : b.index) {
            if (e->a->k != NK::Name || e->a->name == var || b.assigned.count(e->a->name)) continue;
            LVar* base = lookup(e->a->name);
            if (!base) continue;
            const size_t r = e->list.size();
            std::vector<std::string> dim, stride;
            std::string ptr = base->c + ".p";
            std::set<std::string> need;
            if (base->t == JT::Mat && r == 2) { ptr = base->c + ".d"; dim = {base->c + ".r", base->c + ".c"}; stride = {base->c + ".c", ""}; }
            else if (base->t == JT::Mat && r == 1) {
                ptr = base->c + ".d"; dim = {"(" + base->c + ".r * " + base->c + ".c)"}; stride = {""};
                need.insert("(" + base->c + ".r == 1 || " + base->c + ".c == 1)");
            } else if ((base->t == JT::ArrF || base->t == JT::ArrI) && r == 1) { dim = {base->c + ".n"}; stride = {""}; }
            else if (isTen(base->t) && tenRank(base->t) == (int)r) {
                for (size_t k = 0; k < r; k++) { dim.push_back(base->c + ".d[" + std::to_string(k) + "]"); stride.push_back(base->c + ".s[" + std::to_string(k) + "]"); }
            } else continue;
            bool ok = true;
            std::vector<Affine> ix(r);
            for (size_t k = 0; k < r && ok; k++) ok = e->list[k]->k != NK::Slice && affine(e->list[k], b, var, ix[k]);
            if (!ok) continue;
            std::string at;
            for (size_t k = 0; k < r; k++) {
                need.insert(ix[k].var ? "ax_in(" + first + ix[k].off + ", " + last + ix[k].off + ", " + dim[k] + ")" : "ax_in(" + ix[k].off + ", " + ix[k].off + ", " + dim[k] + ")");
                if (!ix[k].var) { ptr += " + " + ix[k].off + (stride[k].empty() ? "" : " * " + stride[k]); continue; }
                std::string i = loopVar + ix[k].off;
                if (k + 1 == r && isTen(base->t)) need.insert(stride[k] + " == 1");
                else if (!stride[k].empty()) i = "(" + i + ") * " + name("s", "int64_t", stride[k]);
                at += (at.empty() ? "" : " + ") + i;
            }
            if (at.empty()) at = "0";
            guards.insert(need.begin(), need.end());
            h.access[e] = name("q", "auto", ptr) + "[" + at + "]";
        }
        if (h.access.empty() || guards.size() > 40) return false;
        for (auto& g : guards) h.guard += " && " + g;
        return true;
    }
    // pętla po k = from .. to-1
    void countedLoop(Node* s, const LoopRange& r, const std::string& from, const std::string& to) {
        auto emitLoop = [&] {
            std::string k = fresh("k");
            line("for (int64_t " + k + " = " + from + "; " + k + " < " + to + "; " + k + "++) {");
            ind++;
            scopes.emplace_back();
            LVar* v = declare(s, s->a->name);
            { JT nt = unify(v->t, r.elem, s); if (nt != v->t) { v->t = nt; tu.changed = true; } }
            if (v->t != JT::None) line(std::string(ctype(v->t)) + " " + v->c + " = " + conv(Ex{loopValue(r, k), r.elem}, v->t, s).c + ";");
            loopDepth++;
            block(s->c);
            loopDepth--;
            scopes.pop_back();
            ind--;
            line("}");
        };
        Hoist h;
        auto slot = fn.vars.find({s, s->a->name});
        if (!dry && !tu.gpu && !r.isArr && !r.isFloat && r.elem == JT::I64 && slot != fn.vars.end() && slot->second && slot->second->t == JT::I64) {
            const std::string first = fresh("first"), last = fresh("last");
            if (planHoist(s, slot->second->c, first, last, h)) {
                line("const int64_t " + first + " = " + r.lo + " + (" + from + ") * " + r.st + ", " + last + " = " + r.lo + " + (" + to + " - 1) * " + r.st + ";");
                line("if (" + to + " > " + from + h.guard + ") {");
                ind++;
                for (auto& p : h.pre) line(p);
                hoisted = h.access;
                emitLoop();
                hoisted.clear();
                ind--;
                line("} else {");
                ind++;
                emitLoop();
                ind--;
                line("}");
                return;
            }
        }
        emitLoop();
    }

    void forStmt(Node* s) {
        if (s->name >= 0) nope(s, "etykiety pętli w @jit");
        if (s->d) nope(s, "for ... else w @jit");
        if (s->a->k != NK::Name) nope(s, "rozpakowanie w nagłówku for");
        line("{");
        ind++;
        scopes.emplace_back();
        LoopRange r = rangeOf(s->b, s);
        if (!s->flag) {
            countedLoop(s, r, "0", r.n);
        } else {
            // parallel for: iteracje rozdzielane na wątki; zmienne redukcji mają kopie na wątek
            if (tu.gpu) nope(s, "parallel for w kernelu (równoległość wyznaczają grid i block w cuda.launch)");
            if (parDepth >= 0) nope(s, "zagnieżdżone parallel for");
            tu.parallel = true;
            std::string T = fresh("T");
            line("const int " + T + " = ax_nthreads(" + r.n + ");");
            struct Red { int name; LVar* outer; LVar* shadow; std::string store; };
            std::vector<Red> reds;
            const std::string& rop = s->s;
            for (int nm : s->names) {
                LVar* o = lookup(nm);
                if (!o) nope(s, "zmienna redukcji '" + nameOf(nm) + "' musi być zdefiniowana przed pętlą");
                if (o->t != JT::None && !isNum(o->t)) nope(s, "zmienna redukcji musi być liczbą");
                reds.push_back(Red{nm, o, nullptr, fresh("red")});
            }
            auto identity = [&](JT t) -> std::string {
                if (rop == "+" || rop == "|" || rop == "xor" || rop == "or") return t == JT::F64 ? "0.0" : t == JT::Bool ? "false" : "0";
                if (rop == "*") return t == JT::F64 ? "1.0" : "1";
                if (rop == "and") return "true";
                if (rop == "&") return "-1";
                if (rop == "min") return t == JT::F64 ? "HUGE_VAL" : "INT64_MAX";
                if (rop == "max") return t == JT::F64 ? "(-HUGE_VAL)" : "INT64_MIN";
                nope(s, "operator redukcji '" + rop + "'");
            };
            for (auto& rd : reds) if (rd.outer->t != JT::None)
                line("std::vector<" + std::string(rd.outer->t == JT::F64 ? "double" : "int64_t") + "> " + rd.store + "((size_t)" + T + ", " + identity(rd.outer->t == JT::Bool ? JT::I64 : rd.outer->t) + ");");
            std::string k0 = fresh("k"), k1 = fresh("k"), tid = fresh("tid");
            line("ax_parfor(" + r.n + ", " + T + ", [&](int64_t " + k0 + ", int64_t " + k1 + ", int " + tid + ") {");
            ind++;
            int savedPar = parDepth, savedLoop = parLoopDepth;
            scopes.emplace_back();
            parDepth = (int)scopes.size() - 1;
            parLoopDepth = loopDepth;
            for (auto& rd : reds) {
                auto& slot = fn.vars[{s, -2 - (int)(&rd - &reds[0])}];
                if (!slot) { slot = std::make_unique<LVar>(); slot->c = "r_" + rd.outer->c; }
                slot->t = rd.outer->t;
                slot->scopeDepth = (int)scopes.size() - 1;
                rd.shadow = slot.get();
                scopes.back()[rd.name] = slot.get();
                reductions.insert(slot.get());
                if (rd.outer->t != JT::None) line(std::string(ctype(rd.outer->t)) + " " + slot->c + " = " + identity(rd.outer->t) + ";");
            }
            countedLoop(s, r, k0, k1);
            for (auto& rd : reds) {
                { JT nt = unify(rd.outer->t, rd.shadow->t, s); if (nt != rd.outer->t) { rd.outer->t = nt; tu.changed = true; } }
                if (rd.outer->t != JT::None) line(rd.store + "[(size_t)" + tid + "] = " + rd.shadow->c + ";");
                reductions.erase(rd.shadow);
            }
            scopes.pop_back();
            parDepth = savedPar;
            parLoopDepth = savedLoop;
            ind--;
            line("});");
            for (auto& rd : reds) {
                if (rd.outer->t == JT::None) continue;
                std::string x = rd.store + "[(size_t)t_]", o = rd.outer->c, comb;
                bool isB = rd.outer->t == JT::Bool;
                if (rop == "+") comb = o + " + " + x;
                else if (rop == "*") comb = o + " * " + x;
                else if (rop == "min") comb = x + " < " + o + " ? " + x + " : " + o;
                else if (rop == "max") comb = x + " > " + o + " ? " + x + " : " + o;
                else if (rop == "and") comb = o + " && (" + x + " != 0)";
                else if (rop == "or") comb = o + " || (" + x + " != 0)";
                else if (rop == "&") comb = o + " & " + x;
                else if (rop == "|") comb = o + " | " + x;
                else comb = o + " ^ " + x;
                line("for (int t_ = 0; t_ < " + T + "; t_++) " + o + " = " + (isB ? "(bool)(" + comb + ")" : std::string(ctype(rd.outer->t)) + "(" + comb + ")") + ";");
            }
        }
        scopes.pop_back();
        ind--;
        line("}");
    }

    void stmt(Node* s) {
        switch (s->k) {
            case NK::Pass: return;
            case NK::ExprStmt: { Ex x = expr(s->a); line("(void)(" + x.c + ");"); return; }
            case NK::Assign: {
                if (s->list.size() == 1 && (s->list[0]->k == NK::Tuple || s->list[0]->k == NK::List)) {
                    Node* tg = s->list[0];
                    if (s->a->k != NK::Tuple || s->a->list.size() != tg->list.size()) nope(s, "rozpakowanie wartości (w @jit tylko (a, b) = (x, y))");
                    std::vector<Ex> vals;
                    for (Node* v : s->a->list) {
                        Ex x = expr(v);
                        if (x.t == JT::None) { vals.push_back(x); continue; }
                        std::string t = fresh("t");
                        line(std::string("const ") + ctype(x.t) + " " + t + " = " + x.c + ";");
                        vals.push_back(Ex{t, x.t});
                    }
                    for (size_t i = 0; i < tg->list.size(); i++) assignTarget(s, tg->list[i], vals[i]);
                    return;
                }
                Ex v = expr(s->a);
                if (s->list.size() > 1 && v.t != JT::None) {
                    std::string t = fresh("t");
                    line(std::string("const ") + ctype(v.t) + " " + t + " = " + v.c + ";");
                    v.c = t;
                }
                for (Node* t : s->list) assignTarget(s, t, v);
                return;
            }
            case NK::AugAssign: {
                if (s->a->k == NK::Name) {
                    Ex cur = nameRef(s->a);
                    assignName(s, s->a->name, arith(s->op, cur, expr(s->b), s), s);
                    return;
                }
                if (s->a->k == NK::Index) {
                    JT et;
                    std::string lv = lvalue(s->a, et);
                    const Rng rg = elemRg;
                    Ex rhs = expr(s->b);
                    if (et == JT::None || rhs.t == JT::None) return;
                    std::string r = fresh("ref");
                    line("{ auto& " + r + " = " + lv + "; " + r + " = " + withRange(conv(arith(s->op, Ex{rg.on ? "(int64_t)" + r : r, et}, rhs, s), et, s).c, et, rg) + "; }");
                    return;
                }
                nope(s, "cel przypisania złożonego");
            }
            case NK::Decl: {
                JT t = JT::None;
                Rng rg;
                if (!tu.typeOf(s->type, t, rg)) nope(s, "typ zmiennej '" + nameOf(s->name) + "' (w @jit: liczby, bool, Matrix)");
                if (t == JT::ArrF || t == JT::ArrI) nope(s, "lokalna lista w @jit (listy tylko jako parametry)");
                Ex init;
                bool has = s->a != nullptr;
                if (has) init = conv(expr(s->a), t, s);
                else if (t == JT::Mat || isBuf(t) || isTen(t)) nope(s, "deklaracja macierzy bez wartości");
                LVar* v = declare(s, s->name);
                v->t = t; v->rg = rg; v->fixed = true;
                line(std::string(ctype(t)) + " " + v->c + " = " + (has ? withRange(init.c, t, rg) : std::string(isFlt(t) ? "0.0" : t == JT::Bool ? "false" : "0")) + ";");
                return;
            }
            case NK::Return: {
                if (parDepth >= 0) nope(s, "return wewnątrz parallel for");
                if (!s->a) {
                    if (fn.retFixed && fn.ret != JT::Void) nope(s, "return bez wartości w funkcji z typem wyniku");
                    if (fn.ret == JT::None) { fn.ret = JT::Void; tu.changed = true; }
                    if (fn.ret != JT::Void) nope(s, "funkcja zwraca raz wartość, raz nic");
                    line("return;");
                    return;
                }
                Ex v = expr(s->a);
                if (fn.retFixed) {
                    if (fn.ret == JT::Void) nope(s, "wartość zwracana z funkcji typu none");
                    line("return " + withRange(conv(v, fn.ret, s).c, fn.ret, fn.retRg) + ";");
                    return;
                }
                if (fn.ret == JT::Void) nope(s, "funkcja zwraca raz wartość, raz nic");
                JT nt = unify(fn.ret, v.t, s);
                if (nt != fn.ret) { fn.ret = nt; tu.changed = true; }
                if (fn.ret != JT::None) line("return " + conv(v, fn.ret, s).c + ";");
                return;
            }
            case NK::If: {
                for (size_t i = 0; i < s->list.size(); i++) {
                    Ex c = expr(s->list[i], true);
                    if (i == 0) line("if (" + truthy(c, s) + ") {");
                    else {
                        // warunek elif może wymagać instrukcji pomocniczych — zagnieżdżamy
                        line("} else if (" + truthy(c, s) + ") {");
                    }
                    braced(s->list2[i]);
                }
                if (s->c) { line("} else {"); braced(s->c); }
                line("}");
                return;
            }
            case NK::While: {
                if (s->name >= 0 || s->c) nope(s, "etykieta / else przy while w @jit");
                Ex c = expr(s->a, true);
                line("while (" + truthy(c, s) + ") {");
                loopDepth++;
                braced(s->b);
                loopDepth--;
                line("}");
                return;
            }
            case NK::For: forStmt(s); return;
            case NK::Break: case NK::Continue:
                if (s->name >= 0) nope(s, "break / continue z etykietą");
                if (loopDepth == 0) nope(s, "break / continue poza pętlą");
                if (parDepth >= 0 && loopDepth == parLoopDepth + 1 && s->k == NK::Break) nope(s, "break wewnątrz parallel for");
                line(s->k == NK::Break ? "break;" : "continue;");
                return;
            case NK::Block: line("{"); braced(s); line("}"); return;
            case NK::Raise: {
                Node* c = s->a;
                if (!c || s->b || c->k != NK::Call || c->a->k != NK::Name || c->list.size() > 1) nope(s, "raise tej postaci (w @jit: raise Typ(\"komunikat\"))");
                int kind = errorKind(nameOf(c->a->name));
                if (!kind) nope(s, "wyjątek typu " + nameOf(c->a->name) + " w @jit");
                std::string msg;
                if (c->list.size() == 1) {
                    Node* a = c->list[0];
                    if (a->k != NK::ArgPos || a->a->k != NK::Str || a->a->flag) nope(s, "komunikat wyjątku musi być literałem tekstowym");
                    msg = a->a->s;
                }
                line("ax_throw(" + std::to_string(kind) + ", " + cstr(msg) + ");");
                return;
            }
            default: break;
        }
        nope(s, "instrukcja nieobsługiwana w kodzie natywnym (try, with, match, klasy, funkcje zagnieżdżone...)");
    }

    void run() {
        FuncDecl* d = fn.d;
        scopes.clear();
        scopes.emplace_back();
        for (size_t i = 0; i < d->params.size(); i++) {
            LVar* v = declare(nullptr, d->params[i].name);
            if (v->t == JT::None) v->t = fn.pt[i];
            if (d->params[i].type) { v->fixed = true; v->rg = fn.prg[i]; v->t = fn.pt[i]; }
            line(std::string(ctype(v->t)) + " " + v->c + " = " + withRange(conv(Ex{"p" + std::to_string(i), fn.pt[i]}, v->t, d->body).c, v->t, v->rg) + ";");
        }
        if (d->exprBody) {
            Ex v = expr(d->body);
            if (fn.retFixed) line("return " + withRange(conv(v, fn.ret, d->body).c, fn.ret, fn.retRg) + ";");
            else {
                JT nt = unify(fn.ret, v.t, d->body);
                if (nt != fn.ret) { fn.ret = nt; tu.changed = true; }
                if (fn.ret != JT::None) line("return " + v.c + ";");
            }
        } else {
            block(d->body, false);
            if (fn.ret == JT::None && !dry) fn.ret = JT::Void;
            if (fn.ret != JT::Void && fn.ret != JT::None) line("ax_throw(5, " + cstr("funkcja '" + d->name + "' nie zwróciła wartości") + ");");
        }
    }
};

std::string signature(const Fn& f, bool gpu = false) {
    std::string s = std::string(f.forceInline ? "AX_INLINE " : gpu ? "static __device__ " : "static ") + ctype(f.ret) + " " + f.cname + "(AxCtx* ctx, const AxVal* G";
    for (size_t i = 0; i < f.pt.size(); i++) s += std::string(", ") + ctype(f.pt[i]) + " p" + std::to_string(i);
    return s + ")";
}

// Analiza (do ustalenia typów) i generowanie kodu wszystkich funkcji jednostki.
void generate(TU& tu) {
    for (int pass = 0; pass < 40; pass++) {
        tu.changed = false;
        for (size_t i = 0; i < tu.fns.size(); i++) { Gen g(tu, *tu.fns[i], true); g.run(); }
        if (!tu.changed) break;
        if (pass == 39) throw NotCompilable{"wnioskowanie typów nie zbiega", 0};
    }
    for (auto& f : tu.fns) if (f->ret == JT::None) f->ret = JT::Void;
    for (size_t i = 0; i < tu.fns.size(); i++) {
        Fn& f = *tu.fns[i];
        Gen g(tu, f, false);
        g.run();
        f.body = g.out;
    }
}

// ======================================================================= kernele @cuda
// Bez nagłówków: źródło kompiluje NVRTC. Funkcje arytmetyczne pochodzą z kPrelude1 (te same reguły co @jit).
// ax_throw zapisuje pierwszy błąd kernela prosto do pamięci komputera i kończy wątek (instrukcja PTX `exit` zwalnia też bariery);
// po zakończeniu kernela cuda.cpp zamienia go na wyjątek.
const char* kCudaPrelude = R"AXP(
#define int64_t long long
#define uint64_t unsigned long long
#define AX_INLINE static __forceinline__ __device__
#define std axm
#define HUGE_VAL (__longlong_as_double(0x7ff0000000000000LL))
struct AxCtx {};
union AxVal { int64_t i; double f; };
template <class T> struct AxBuf { T* p; int64_t n; };
template <class T, int R> struct AxTen { T* p; int64_t d[R], s[R]; };
struct AxErrDev { int kind; int pad; int64_t a, b, tid[3]; char msg[208]; };
// token: adres zapisu błędu w pamięci komputera (48 bitów) i numer; ax_errc: token ostatniego zgłoszonego błędu
__device__ uint64_t ax_errv, ax_errc;
#define AX_ENTER if (ax_errv != ax_tok) ax_errv = ax_tok
[[noreturn]] static __device__ __noinline__ void ax_throw(int kind, const char* m, int64_t a = 0, int64_t b = 0, const char* tail = "") {
    const uint64_t tok = ax_errv, old = *(volatile uint64_t*)&ax_errc;
    if (old != tok && atomicCAS(&ax_errc, old, tok) == old) {
        AxErrDev& e = *(AxErrDev*)(tok & 0xFFFFFFFFFFFFULL);
        int k = 0;
        for (; k < 207 && m[k]; k++) e.msg[k] = m[k];
        for (int j = 0; k < 207 && tail[j]; k++, j++) e.msg[k] = tail[j];
        e.msg[k] = 0;
        e.a = a; e.b = b; e.kind = kind;
        e.tid[0] = (int64_t)blockIdx.x * blockDim.x + threadIdx.x;
        e.tid[1] = (int64_t)blockIdx.y * blockDim.y + threadIdx.y;
        e.tid[2] = (int64_t)blockIdx.z * blockDim.z + threadIdx.z;
    }
    asm volatile("exit;");
    __builtin_unreachable();
}
namespace axm {
#define AX_M1(n) static __forceinline__ __device__ double n(double x) { return ::n(x); } static __forceinline__ __device__ float n(float x) { return ::n##f(x); }
#define AX_M2(n) static __forceinline__ __device__ double n(double x, double y) { return ::n(x, y); } static __forceinline__ __device__ float n(float x, float y) { return ::n##f(x, y); }
AX_M1(sin) AX_M1(cos) AX_M1(tan) AX_M1(asin) AX_M1(acos) AX_M1(atan) AX_M1(sinh) AX_M1(cosh) AX_M1(tanh) AX_M1(exp)
AX_M1(sqrt) AX_M1(log) AX_M1(log10) AX_M1(log2) AX_M1(fabs) AX_M1(floor) AX_M1(ceil) AX_M1(trunc)
AX_M2(pow) AX_M2(atan2) AX_M2(hypot) AX_M2(fmod) AX_M2(fmax)
static __forceinline__ __device__ double nan(const char*) { return __longlong_as_double(0x7ff8000000000000LL); }
template <class T> static __forceinline__ __device__ bool isnan(T x) { return x != x; }
template <class T> static __forceinline__ __device__ bool isinf(T x) { return x == x && x - x != x - x; }
template <class T> static __forceinline__ __device__ bool isfinite(T x) { return x - x == x - x; }
}
)AXP";
const char* kCudaPrelude2 = R"AXP(
static __forceinline__ __device__ float ax_div(float a, float b) { if (b == 0) ax_throw(1, "dzielenie przez zero"); return a / b; }
static __forceinline__ __device__ float ax_ffloordiv(float a, float b) { if (b == 0) ax_throw(1, "dzielenie całkowite przez zero"); return ::floorf(a / b); }
static __forceinline__ __device__ float ax_fmod(float a, float b) { if (b == 0) ax_throw(1, "modulo przez zero"); float m = ::fmodf(a, b); if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
static __forceinline__ __device__ float ax_sqrt(float x) { if (x < 0) ax_throw(3, "sqrt() z liczby ujemnej (w kernelu @cuda nie ma liczb zespolonych)"); return ::sqrtf(x); }
static __forceinline__ __device__ float ax_log(float x) { if (x <= 0) ax_throw(3, "log() z liczby niedodatniej"); return ::logf(x); }
static __forceinline__ __device__ float ax_log10(float x) { if (x <= 0) ax_throw(3, "log10() z liczby niedodatniej"); return ::log10f(x); }
static __forceinline__ __device__ float ax_log2(float x) { if (x <= 0) ax_throw(3, "log2() z liczby niedodatniej"); return ::log2f(x); }
static __forceinline__ __device__ int64_t ax_f2i(float x) { if (!(x > -9.2e18f && x < 9.2e18f)) ax_throw(4, "liczba poza zakresem i64"); return (int64_t)x; }
#ifndef AX_NOCHECK
template <class T> static __forceinline__ __device__ T& ax_el(const AxBuf<T>& a, int64_t i) { const int64_t k = i < 0 ? i + a.n : i; if ((uint64_t)k >= (uint64_t)a.n) ax_throw(2, "indeks bufora %lld poza zakresem (długość %lld)", i, a.n); return a.p[k]; }
#else
template <class T> static __forceinline__ __device__ T& ax_el(const AxBuf<T>& a, int64_t i) { return a.p[i < 0 ? i + a.n : i]; }
#endif
#ifndef AX_NOCHECK
static __forceinline__ __device__ int64_t ax_dim(int64_t d, int64_t s, int64_t i) { const int64_t k = i < 0 ? i + d : i; if ((uint64_t)k >= (uint64_t)d) ax_throw(2, "indeks tensora %lld poza zakresem (rozmiar wymiaru: %lld)", i, d); return k * s; }
#else
static __forceinline__ __device__ int64_t ax_dim(int64_t d, int64_t s, int64_t i) { return (i < 0 ? i + d : i) * s; }
#endif
template <class T> static __forceinline__ __device__ T& ax_at(const AxTen<T, 1>& a, int64_t i) { return a.p[ax_dim(a.d[0], a.s[0], i)]; }
template <class T> static __forceinline__ __device__ T& ax_at(const AxTen<T, 2>& a, int64_t i, int64_t j) { return a.p[ax_dim(a.d[0], a.s[0], i) + ax_dim(a.d[1], a.s[1], j)]; }
template <class T> static __forceinline__ __device__ T& ax_at(const AxTen<T, 3>& a, int64_t i, int64_t j, int64_t k) { return a.p[ax_dim(a.d[0], a.s[0], i) + ax_dim(a.d[1], a.s[1], j) + ax_dim(a.d[2], a.s[2], k)]; }
template <class T> static __forceinline__ __device__ T& ax_at(const AxTen<T, 4>& a, int64_t i, int64_t j, int64_t k, int64_t l) { return a.p[ax_dim(a.d[0], a.s[0], i) + ax_dim(a.d[1], a.s[1], j) + ax_dim(a.d[2], a.s[2], k) + ax_dim(a.d[3], a.s[3], l)]; }
template <class T> static __forceinline__ __device__ T& ax_el(const AxTen<T, 1>& a, int64_t i) { return ax_at(a, i); }
static __forceinline__ __device__ int64_t ax_rng(int64_t v, int64_t lo, int64_t hi, const char* tn) { if (v < lo || v > hi) ax_throw(4, "wartość %lld poza zakresem typu ", v, 0, tn); return v; }
static __forceinline__ __device__ int ax_atomic_add(int* p, int v) { return atomicAdd(p, v); }
static __forceinline__ __device__ int64_t ax_atomic_add(int64_t* p, int64_t v) { return (int64_t)atomicAdd((uint64_t*)p, (uint64_t)v); }
static __forceinline__ __device__ float ax_atomic_add(float* p, float v) { return atomicAdd(p, v); }
static __forceinline__ __device__ double ax_atomic_add(double* p, double v) { return atomicAdd(p, v); }
static __forceinline__ __device__ int ax_bits(float x) { return __float_as_int(x); }
static __forceinline__ __device__ int64_t ax_bits(double x) { return __double_as_longlong(x); }
static __forceinline__ __device__ float ax_real(int x) { return __int_as_float(x); }
static __forceinline__ __device__ double ax_real(int64_t x) { return __longlong_as_double(x); }
static __forceinline__ __device__ int ax_cas(int* p, int o, int n) { return atomicCAS(p, o, n); }
static __forceinline__ __device__ int64_t ax_cas(int64_t* p, int64_t o, int64_t n) { return (int64_t)atomicCAS((uint64_t*)p, (uint64_t)o, (uint64_t)n); }
template <bool Min, class B, class T> static __device__ T ax_atomic_sel(T* p, T v) {
    B* q = (B*)p;
    B old = *(volatile B*)q;
    for (;;) {
        const T cur = ax_real(old);
        if (!(Min ? v < cur : v > cur)) return cur;
        const B seen = ax_cas(q, old, ax_bits(v));
        if (seen == old) return cur;
        old = seen;
    }
}
static __forceinline__ __device__ int ax_atomic_min(int* p, int v) { return atomicMin(p, v); }
static __forceinline__ __device__ int ax_atomic_max(int* p, int v) { return atomicMax(p, v); }
static __forceinline__ __device__ int64_t ax_atomic_min(int64_t* p, int64_t v) { return atomicMin(p, v); }
static __forceinline__ __device__ int64_t ax_atomic_max(int64_t* p, int64_t v) { return atomicMax(p, v); }
static __device__ float ax_atomic_min(float* p, float v) { return ax_atomic_sel<true, int>(p, v); }
static __device__ float ax_atomic_max(float* p, float v) { return ax_atomic_sel<false, int>(p, v); }
static __device__ double ax_atomic_min(double* p, double v) { return ax_atomic_sel<true, int64_t>(p, v); }
static __device__ double ax_atomic_max(double* p, double v) { return ax_atomic_sel<false, int64_t>(p, v); }
)AXP";

GT gtOf(JT t) {
    if (isTen(t)) return (GT)((int)GT::Ten0 + (int)t - (int)JT::Ten0);
    switch (t) {
        case JT::Bool: return GT::Bool;
        case JT::I64: return GT::I64;
        case JT::F32: return GT::F32;
        case JT::F64: return GT::F64;
        case JT::BufF32: return GT::BufF32;
        case JT::BufF64: return GT::BufF64;
        case JT::BufI32: return GT::BufI32;
        case JT::BufI64: return GT::BufI64;
        default: return GT::BufU8;
    }
}
void replaceAll(std::string& s, const std::string& a, const std::string& b) {
    for (size_t p = 0; (p = s.find(a, p)) != std::string::npos; p += b.size()) s.replace(p, a.size(), b);
}
void noRecursion(Fn* f, std::set<Fn*>& path, std::set<Fn*>& done) {
    if (done.count(f)) return;
    if (!path.insert(f).second) nope(f->d->body, "rekurencja (funkcja '" + f->d->name + "')");
    for (Fn* c : f->calls) noRecursion(c, path, done);
    path.erase(f);
    done.insert(f);
}
}   // namespace

std::string cudaPrelude() {
    std::string pre = kPrelude1;
    pre = pre.substr(pre.find("static inline double ax_div("));
    const size_t rng = pre.find("static inline int64_t ax_rng(");
    if (rng != std::string::npos) pre.erase(rng, pre.find('\n', rng) + 1 - rng);      // zgłasza błąd inaczej (kCudaPrelude2)
    replaceAll(pre, "static inline", "static __forceinline__ __device__");
    return kCudaPrelude + pre + kCudaPrelude2;
}

bool cudaTranslate(Interp& I, FunctionObj* f, bool check, CudaUnit& out, std::string& why) {
    FuncDecl* d = f->decl;
    try {
        TU tu(I);
        tu.gpu = true;
        tu.check = check;
        std::vector<JT> types;
        for (auto& p : d->params) {
            JT t = JT::None;
            Rng rg;
            if (!p.type) nope(d->body, "parametr '" + nameOf(p.name) + "' nie ma typu (liczby, bool, buffer<T>, tensor<T, ?>)");
            if (!gpuType(p.type, t, rg)) nope(d->body, "typ parametru '" + nameOf(p.name) + "' (dozwolone: liczby, bool, buffer<f32 | f64 | i32 | i64 | u8>, tensor<T, wymiary>)");
            types.push_back(t);
        }
        Fn* root = tu.instance(d, f->closure, types, d->body);
        generate(tu);
        if (root->ret != JT::Void) nope(d->body, "kernel nie może zwracać wartości — wynik zapisz do bufora (mut)");
        std::set<Fn*> path, done;
        noRecursion(root, path, done);
        std::string s = "// Axiom @cuda: " + d->name + "\n";
        if (!check) s += "#define AX_NOCHECK\n";
        s += cudaPrelude();
        for (auto& g : tu.fns) s += signature(*g, true) + ";\n";
        for (auto& g : tu.fns) s += signature(*g, true) + " {\n" + g->body + "}\n";
        s += "struct AxG { AxVal v[" + std::to_string(std::max<size_t>(1, tu.globals.size())) + "]; };\n";
        s += "extern \"C\" __global__ void axk(uint64_t ax_tok, AxG g";
        for (size_t i = 0; i < root->pt.size(); i++) s += std::string(", ") + ctype(root->pt[i]) + " a" + std::to_string(i);
        s += ") {\n    AX_ENTER;\n    " + root->cname + "(nullptr, g.v";
        for (size_t i = 0; i < root->pt.size(); i++) s += ", a" + std::to_string(i);
        s += ");\n}\n";
        replaceAll(s, "@jit", "@cuda");
        out.src = s;
        for (JT t : root->pt) out.params.push_back(gtOf(t));
        for (auto& g : tu.globals) out.globals.push_back(CudaGlobal{g.env, g.name, gtOf(g.t)});
        return true;
    } catch (NotCompilable& nc) {
        why = nc.why;
        replaceAll(why, "@jit", "@cuda");
        replaceAll(why, "float, zeros, ones, assert", "float, f32, assert, moduł gpu");
        if (nc.line) why += " (linia " + std::to_string(nc.line) + ")";
    }
    return false;
}

namespace {
// ======================================================================= kompilator systemowy i pamięć podręczna
std::string toUtf8(const fs::path& p) { auto u = p.u8string(); return std::string(u.begin(), u.end()); }

std::string hashHex(const std::string& s) {
    uint64_t h1 = 1469598103934665603ull, h2 = 0x9E3779B97F4A7C15ull;
    for (unsigned char c : s) { h1 = (h1 ^ c) * 1099511628211ull; h2 = (h2 + c) * 0xff51afd7ed558ccdull; h2 ^= h2 >> 29; }
    char b[40];
    std::snprintf(b, sizeof b, "%016llx%08llx", (unsigned long long)h1, (unsigned long long)(h2 & 0xffffffffull));
    return b;
}

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w((size_t)std::max(0, n - 1), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}
std::string runCapture(const std::string& cmd) {
    std::string out;
    std::FILE* p = _wpopen(widen(cmd).c_str(), L"rb");
    if (!p) return out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    _pclose(p);
    return out;
}
int runQuiet(const std::string& cmd) { return _wsystem(widen(cmd).c_str()); }
#else
std::string runCapture(const std::string& cmd) {
    std::string out;
    std::FILE* p = popen(cmd.c_str(), "r");
    if (!p) return out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}
int runQuiet(const std::string& cmd) { return std::system(cmd.c_str()); }
#endif

std::string userCacheDir() {
#ifdef _WIN32
    const char* base = std::getenv("LOCALAPPDATA");
    fs::path p = base ? fs::u8path(base) / "Axiom" : fs::temp_directory_path() / "Axiom";
#else
    const char* home = std::getenv("HOME");
    fs::path p = home ? fs::u8path(home) / ".cache" / "axiom" : fs::temp_directory_path() / "axiom";
#endif
    std::error_code ec;
    fs::create_directories(p, ec);
    return toUtf8(p);
}

}   // namespace

// Środowisko kompilatora C++ (Windows: plik .bat ustawiający PATH / INCLUDE / LIB dla MSVC).
struct CxxTool { bool ok = false; std::string envBat, cxx, why; };
const CxxTool& cxxTool() {
    static CxxTool tool;
    static bool done = false;
    if (done) return tool;
    done = true;
    if (const char* off = std::getenv("AXIOM_JIT")) if (off[0] == '0') { tool.why = "kompilacja natywna wyłączona (AXIOM_JIT=0)"; return tool; }
#ifdef _WIN32
    if (std::getenv("INCLUDE") && !runCapture("where cl 2>nul").empty()) { tool.ok = true; return tool; }   // wiersz poleceń programisty
    std::string bat = userCacheDir() + "\\msvc_env.bat";
    std::string cached;
    if (readAllFile(bat, cached)) {
        size_t a = cached.find("@rem cl="), b = cached.find('\n');
        if (a == 0 && b != std::string::npos) {
            std::string cl = cached.substr(8, b - 8);
            while (!cl.empty() && (cl.back() == '\r' || cl.back() == ' ')) cl.pop_back();
            std::error_code ec;
            if (fs::exists(fs::u8path(cl), ec)) { tool.ok = true; tool.envBat = bat; return tool; }
        }
    }
    const char* pf = std::getenv("ProgramFiles(x86)");
    std::string vswhere = std::string(pf ? pf : "C:\\Program Files (x86)") + "\\Microsoft Visual Studio\\Installer\\vswhere.exe";
    std::error_code ec;
    if (!fs::exists(fs::u8path(vswhere), ec)) { tool.why = "nie znaleziono kompilatora C++ (Visual Studio z narzędziami C++)"; return tool; }
    std::string vs = runCapture("\"\"" + vswhere + "\" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath\"");
    while (!vs.empty() && (vs.back() == '\n' || vs.back() == '\r' || vs.back() == ' ')) vs.pop_back();
    if (vs.empty()) { tool.why = "Visual Studio bez narzędzi C++ (Desktop development with C++)"; return tool; }
    std::string env = runCapture("\"chcp 65001 >nul && \"" + vs + "\\VC\\Auxiliary\\Build\\vcvars64.bat\" >nul 2>&1 && set\"");
    std::map<std::string, std::string> vars;
    size_t st = 0;
    while (st < env.size()) {
        size_t e = env.find('\n', st);
        std::string ln = env.substr(st, e == std::string::npos ? std::string::npos : e - st);
        st = e == std::string::npos ? env.size() : e + 1;
        while (!ln.empty() && ln.back() == '\r') ln.pop_back();
        size_t eq = ln.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string k = ln.substr(0, eq);
        for (auto& c : k) c = (char)std::toupper((unsigned char)c);
        vars[k] = ln.substr(eq + 1);
    }
    std::string cl;
    {
        const std::string& path = vars["PATH"];
        size_t p0 = 0;
        while (p0 < path.size() && cl.empty()) {
            size_t e = path.find(';', p0);
            std::string dir = path.substr(p0, e == std::string::npos ? std::string::npos : e - p0);
            p0 = e == std::string::npos ? path.size() : e + 1;
            if (!dir.empty() && fs::exists(fs::u8path(dir) / "cl.exe", ec)) cl = dir + "\\cl.exe";
        }
    }
    if (cl.empty() || vars["INCLUDE"].empty()) { tool.why = "nie udało się przygotować środowiska MSVC (vcvars64.bat)"; return tool; }
    std::string content = "@rem cl=" + cl + "\r\n";
    for (const char* k : {"PATH", "INCLUDE", "LIB", "LIBPATH"}) content += std::string("@set \"") + k + "=" + vars[k] + "\"\r\n";
    writeAllFile(bat, content);
    tool.ok = true;
    tool.envBat = bat;
#else
    for (const char* c : {"c++", "g++", "clang++"}) {
        if (!runCapture(std::string("command -v ") + c + " 2>/dev/null").empty()) { tool.ok = true; tool.cxx = c; return tool; }
    }
    tool.why = "nie znaleziono kompilatora C++ (c++ / g++ / clang++)";
#endif
    return tool;
}

bool cxxAvailable(std::string* why) {
    const CxxTool& t = cxxTool();
    if (!t.ok && why) *why = t.why;
    return t.ok;
}

// Uruchamia narzędzie MSVC / systemowe w przygotowanym środowisku; wynik (stdout + stderr) trafia do pliku log.
int runTool(const std::string& commandLine, const std::string& logPath) {
    const CxxTool& t = cxxTool();
#ifdef _WIN32
    std::string bat = logPath + ".bat";
    std::string content = "@echo off\r\nchcp 65001 >nul\r\n";
    if (!t.envBat.empty()) content += "call \"" + t.envBat + "\"\r\n";
    content += commandLine + " > \"" + logPath + "\" 2>&1\r\n";
    writeAllFile(bat, content);
    int rc = runQuiet("\"" + bat + "\"");
    std::error_code ec;
    fs::remove(fs::u8path(bat), ec);
    return rc;
#else
    (void)t;
    return runQuiet(commandLine + " > '" + logPath + "' 2>&1");
#endif
}

const char* nativeLibExt() {
#ifdef _WIN32
    return ".dll";
#elif defined(__APPLE__)
    return ".dylib";
#else
    return ".so";
#endif
}

std::string jitCacheDir(Interp& I) {
    std::error_code ec;
    if (!I.scriptDir.empty()) {
        fs::path p = fs::u8path(I.scriptDir) / ".axcache";
        if (fs::is_directory(fs::u8path(I.scriptDir), ec)) {
            fs::create_directories(p, ec);
            if (!ec && fs::is_directory(p, ec)) return toUtf8(p);
        }
    }
    fs::path p = fs::u8path(userCacheDir()) / "cache";
    fs::create_directories(p, ec);
    return toUtf8(p);
}

void* loadNativeLibrary(const std::string& path) {
#ifdef _WIN32
    return (void*)LoadLibraryW(widen(path).c_str());
#else
    return dlopen(path.c_str(), RTLD_NOW);
#endif
}
void* nativeSymbol(void* lib, const std::string& name) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, name.c_str());
#else
    return dlsym(lib, name.c_str());
#endif
}

// Kompiluje źródło C++ do biblioteki dynamicznej w pamięci podręcznej (albo bierze gotową / dołączoną do programu).
bool compileNative(Interp& I, const std::string& src, bool fast, std::string& libPath, std::string& err) {
    std::string name = "axjit_" + hashHex(src + (fast ? "|fast" : "")) + nativeLibExt();
    std::string dir = jitCacheDir(I);
    fs::path lib = fs::u8path(dir) / name;
    libPath = toUtf8(lib);
    std::error_code ec;
    if (fs::exists(lib, ec)) return true;
    std::string blob;
    if (embeddedNative(name, blob)) return writeAllFile(libPath, blob);
    const CxxTool& tool = cxxTool();
    if (!tool.ok) { err = tool.why; return false; }
    std::string base = toUtf8(fs::u8path(dir) / ("axjit_tmp_" + hashHex(src) + "_" + std::to_string((long long)
#ifdef _WIN32
        GetCurrentProcessId()
#else
        getpid()
#endif
    )));
    std::string cpp = base + ".cpp", log = base + ".log", tmpLib = base + nativeLibExt();
    if (!writeAllFile(cpp, src)) { err = "nie można zapisać pliku w " + dir; return false; }
#ifdef _WIN32
    std::string cmd = "cl /nologo /utf-8 /std:c++17 /O2 /EHsc /MT /LD " + std::string(fast ? "/fp:fast " : "") + "/Fo\"" + base + ".obj\" /Fe\"" + tmpLib + "\" \"" + cpp +
                      "\" /link /NOLOGO /INCREMENTAL:NO /NOIMPLIB /NOEXP";
#else
    std::string cmd = tool.cxx + " -std=c++17 -O3 -ffp-contract=off " + (fast ? "-ffast-math " : "") + "-shared -fPIC -o '" + tmpLib + "' '" + cpp + "' -lpthread";
#endif
    int rc = runTool(cmd, log);
    bool ok = rc == 0 && fs::exists(fs::u8path(tmpLib), ec);
    if (!ok) {
        std::string l;
        readAllFile(log, l);
        if (l.size() > 600) l.resize(600);
        err = "błąd kompilatora C++: " + l;
    } else {
        fs::rename(fs::u8path(tmpLib), lib, ec);
        if (ec) fs::remove(fs::u8path(tmpLib), ec);
    }
    bool keep = std::getenv("AXIOM_JIT_KEEP") != nullptr;
    for (const char* ext : {".obj", ".log", ".exp", ".lib"}) fs::remove(fs::u8path(base + ext), ec);
    if (!keep) fs::remove(fs::u8path(cpp), ec);
    return ok;
}

namespace {

// ======================================================================= funkcje @jit w czasie wykonania
struct Compiled {
    bool ok = false;
    std::string why;
    JitFnPtr fn = nullptr, mapFn = nullptr;
    std::vector<JT> pt;
    JT ret = JT::Void;
    std::vector<Global> globals;
};

struct JitEntry {
    Value fnVal;
    FunctionObj* f = nullptr;
    bool strict = false, check = true, fast = false, elementwise = false;
    std::map<std::string, Compiled> variants;
    const Compiled* quick = nullptr;       // ostatni wariant przyjmujący same liczby (jitQuick)
    std::string lastStatus = "jeszcze nie wywołana";
};

std::vector<std::unique_ptr<JitEntry>> g_entries;

Value jitInvoke(Interp& I, Value self, Args& a);

JitEntry* entryOf(const Value& v) {
    if (!isKind(v, Kind::Builtin)) return nullptr;
    auto* b = as<BuiltinObj>(v);
    if (b->fn != jitInvoke || !b->data.isInt()) return nullptr;
    return g_entries[(size_t)b->data.i].get();
}
FunctionObj* entryFunction(JitEntry* e) { return e->f; }

struct CallState { Interp* I; std::vector<Value> created; };

void hostMatNew(AxCtxH* ctx, int64_t r, int64_t c, double fill, AxMatH* out) {
    auto* st = static_cast<CallState*>(ctx->host);
    if (r < 0 || c < 0 || (double)r * (double)c > 4e8) { out->h = nullptr; return; }
    Value m = mkMatrix(r, c, fill);
    st->created.push_back(m);
    auto* mo = as<MatrixObj>(m);
    out->d = mo->d.data(); out->r = r; out->c = c; out->h = mo;
}

JT runtimeType(const Value& v) {
    if (v.isBool()) return JT::Bool;
    if (v.isInt()) return JT::I64;
    if (v.isFloat()) return JT::F64;
    if (isKind(v, Kind::Matrix)) return JT::Mat;
    if (isTensor(v)) {
        int dt = 0;
        int64_t off = 0, d[4], st[4];
        const int r = tensorHost(v) ? tensorView(v, dt, off, d, st) : 0;
        return r >= 1 && r <= 4 ? (JT)((int)JT::Ten0 + dt * 4 + r - 1) : JT::None;
    }
    if (isKind(v, Kind::List)) {
        bool allInt = true;
        for (auto& x : as<ListObj>(v)->items) {
            if (x.isInt()) continue;
            if (x.isFloat()) allInt = false;
            else return JT::None;
        }
        return allInt && !as<ListObj>(v)->items.empty() ? JT::ArrI : JT::ArrF;
    }
    return JT::None;
}

// Buduje i kompiluje jednostkę dla funkcji o danych typach parametrów.
Compiled build(Interp& I, JitEntry* e, const std::vector<JT>& types, const std::vector<bool>& mapped) {
    Compiled c;
    try {
        TU tu(I);
        tu.check = e->check;
        Fn* root = tu.instance(e->f->decl, e->f->closure, types, e->f->decl->body);
        generate(tu);
        bool anyMapped = false;
        for (bool m : mapped) anyMapped = anyMapped || m;
        if (anyMapped) {
            tu.parallel = true;
            if (root->ret != JT::F64 && root->ret != JT::I64 && root->ret != JT::Bool) throw NotCompilable{"funkcja elementowa musi zwracać liczbę", 0};
        }
        std::string src = "// Axiom @jit: " + e->f->decl->name + "\n";
        if (!tu.check) src += "#define AX_NOCHECK\n";
        if (tu.parallel) src += "#define AX_PARALLEL\n";
        src += kPrelude1;
        src += kPrelude2;
        for (auto& f : tu.fns) src += signature(*f) + ";\n";
        for (auto& f : tu.fns) src += signature(*f) + " {\n" + f->body + "}\n";
        auto argList = [&](bool map) {
            std::string s;
            for (size_t i = 0; i < root->pt.size(); i++) {
                s += ", ";
                if (map && mapped[i]) {
                    std::string el = "a[" + std::to_string(i) + "].m.d[k]";
                    s += root->pt[i] == JT::F64 ? el : root->pt[i] == JT::Bool ? "(" + el + " != 0)" : "(int64_t)" + el;
                    continue;
                }
                switch (root->pt[i]) {
                    case JT::Bool: s += "(a[" + std::to_string(i) + "].i != 0)"; break;
                    case JT::I64: s += "a[" + std::to_string(i) + "].i"; break;
                    case JT::F64: s += "a[" + std::to_string(i) + "].f"; break;
                    case JT::Mat: s += "a[" + std::to_string(i) + "].m"; break;
                    case JT::ArrF: s += "a[" + std::to_string(i) + "].af"; break;
                    default:
                        if (isTen(root->pt[i])) s += std::string("ax_ten<") + ctype(root->pt[i]) + ">(a[" + std::to_string(i) + "].t)";
                        else s += "a[" + std::to_string(i) + "].ai";
                        break;
                }
            }
            return s;
        };
        src += "AX_EXPORT int axj_entry(AxCtx* ctx, const AxVal* G, const AxVal* a, AxVal* r) {\n    AX_TRY\n    ";
        std::string callc = root->cname + "(ctx, G" + argList(false) + ")";
        switch (root->ret) {
            case JT::Void: src += callc + ";"; break;
            case JT::Bool: src += "r->i = (int64_t)" + callc + ";"; break;
            case JT::I64: src += "r->i = " + callc + ";"; break;
            case JT::F64: src += "r->f = " + callc + ";"; break;
            case JT::Mat: src += "r->m = " + callc + ";"; break;
            default: throw NotCompilable{"funkcja natywna nie może zwracać listy ani tensora", 0};
        }
        src += "\n    return 0;\n    AX_CATCH\n}\n";
        if (anyMapped) {
            src += "AX_EXPORT int axj_map(AxCtx* ctx, const AxVal* G, const AxVal* a, AxVal* r) {\n    AX_TRY\n"
                   "    const int64_t n = r->m.r * r->m.c;\n    const int T = n < 2048 ? 1 : ax_nthreads(n);\n"
                   "    ax_parfor(n, T, [&](int64_t k0, int64_t k1, int) { for (int64_t k = k0; k < k1; k++) r->m.d[k] = (double)" +
                   root->cname + "(ctx, G" + argList(true) + "); });\n    return 0;\n    AX_CATCH\n}\n";
        }
        std::string lib, err;
        if (!compileNative(I, src, e->fast, lib, err)) { c.why = err; return c; }
        void* h = loadNativeLibrary(lib);
        if (!h) { c.why = "nie można załadować " + lib; return c; }
        c.fn = (JitFnPtr)nativeSymbol(h, "axj_entry");
        if (anyMapped) c.mapFn = (JitFnPtr)nativeSymbol(h, "axj_map");
        if (!c.fn || (anyMapped && !c.mapFn)) { c.why = "brak punktu wejścia w " + lib; return c; }
        c.pt = root->pt;
        c.ret = root->ret;
        c.globals = tu.globals;
        c.ok = true;
    } catch (NotCompilable& nc) {
        c.why = nc.why + (nc.line ? " (linia " + std::to_string(nc.line) + ")" : "");
    } catch (AxThrow& t) {
        c.why = I.str(t.exc);
    }
    return c;
}

// Liczby listy skopiowane do ciągłej pamięci (bez zerowania przed zapisem).
template <class T> struct ListBuf {
    std::unique_ptr<T[]> p;
    size_t n = 0;
    explicit ListBuf(size_t k) : p(new T[k ? k : 1]), n(k) {}
};
bool marshal(const Value& v, JT t, AxValH& out, std::vector<ListBuf<double>>& fbuf, std::vector<ListBuf<int64_t>>& ibuf) {
    if (isTen(t)) {
        if (!isTensor(v) || !(out.t.p = tensorHost(v))) return false;
        int dt = 0;
        int64_t off = 0, d[4], st[4];
        const int r = tensorView(v, dt, off, d, st);
        if (dt != tenElem(t) || r != tenRank(t)) return false;
        for (int k = 0; k < r; k++) { out.t.ds[k] = d[k]; out.t.ds[r + k] = st[k]; }
        return true;
    }
    switch (t) {
        case JT::Bool: if (!v.isBool()) return false; out.i = v.b ? 1 : 0; return true;
        case JT::I64: if (v.isInt()) out.i = v.i; else if (v.isBool()) out.i = v.b; else return false; return true;
        case JT::F64: if (v.isFloat()) out.f = v.f; else if (v.isInt()) out.f = (double)v.i; else return false; return true;
        case JT::Mat: {
            if (!isKind(v, Kind::Matrix)) return false;
            auto* m = as<MatrixObj>(v);
            if (!m->im.empty()) return false;   // macierz zespolona: kod natywny zna tylko f64 — wykona interpreter
            out.m.d = m->d.data(); out.m.r = m->r; out.m.c = m->c; out.m.h = m;
            return true;
        }
        case JT::ArrF: {
            if (!isKind(v, Kind::List)) return false;
            auto& items = as<ListObj>(v)->items;
            fbuf.emplace_back(items.size());
            double* p = fbuf.back().p.get();
            for (size_t i = 0; i < items.size(); i++) { if (!items[i].isNum()) return false; p[i] = items[i].num(); }
            out.a.p = p; out.a.n = (int64_t)items.size();
            return true;
        }
        case JT::ArrI: {
            if (!isKind(v, Kind::List)) return false;
            auto& items = as<ListObj>(v)->items;
            ibuf.emplace_back(items.size());
            int64_t* p = ibuf.back().p.get();
            for (size_t i = 0; i < items.size(); i++) { if (!items[i].isInt()) return false; p[i] = items[i].i; }
            out.a.p = p; out.a.n = (int64_t)items.size();
            return true;
        }
        default: return false;
    }
}

constexpr size_t kQuickArgs = 8;
// Wywołanie z samymi liczbami dokładnie takich typów, dla jakich powstał kod: bez kontroli adnotacji i kopiowania.
bool jitQuick(Interp& I, const Compiled& c, const Args& a, Value& out) {
    const size_t n = a.pos.size();
    if (n != c.pt.size() || !a.kw.empty() || g_debugHook) return false;
    AxValH av[kQuickArgs + 1], rv;
    for (size_t i = 0; i < n; i++) {
        const Value& v = a.pos[i];
        switch (c.pt[i]) {
            case JT::F64: if (!v.isFloat()) return false; av[i].f = v.f; break;
            case JT::I64: if (!v.isInt()) return false; av[i].i = v.i; break;
            default: if (!v.isBool()) return false; av[i].i = v.b; break;
        }
    }
    CallState st{&I, {}};
    AxCtxH ctx;
    ctx.err = 0; ctx.msg[0] = 0; ctx.host = &st; ctx.mat_new = hostMatNew;
    AxValH none{};
    if (int rc = c.fn(&ctx, &none, av, &rv)) I.raise(errorClass(rc), ctx.msg);
    out = c.ret == JT::F64 ? Value::flt(rv.f) : c.ret == JT::I64 ? Value::integer(rv.i) : c.ret == JT::Bool ? Value::boolean(rv.i != 0) : Value();
    return true;
}
bool quickFits(const JitEntry& e, const Compiled& c, bool anyMapped) {
    if (!c.ok || anyMapped || !c.globals.empty() || c.pt.size() > kQuickArgs) return false;
    if (c.ret != JT::F64 && c.ret != JT::I64 && c.ret != JT::Bool && c.ret != JT::Void) return false;
    for (size_t i = 0; i < c.pt.size(); i++) {
        if (c.pt[i] != JT::F64 && c.pt[i] != JT::I64 && c.pt[i] != JT::Bool) return false;
        JT t = JT::None;
        Rng rg;
        const TypeNode* tn = e.f->decl->params[i].type;
        if (tn && (!typeFromNode(e.f->decl->params[i].type, t, rg) || rg.on || t != c.pt[i] || (t == JT::F64 && tn->name != "f64" && tn->name != "float"))) return false;
    }
    return true;
}

Value jitInvoke(Interp& I, Value self, Args& a) {
    JitEntry* e = g_entries[(size_t)self.i].get();
    if (e->quick) { Value out; if (jitQuick(I, *e->quick, a, out)) return out; }
    FuncDecl* d = e->f->decl;
    auto interpret = [&]() { return I.callFunction(e->f, a, nullptr); };
    if (!a.kw.empty() || g_debugHook || a.pos.size() != d->params.size()) return interpret();
    // typy parametrów: z adnotacji (po sprawdzeniu / konwersji jak w interpreterze) albo z wartości
    std::vector<Value> args = a.pos;
    std::vector<JT> types(args.size());
    std::vector<bool> mapped(args.size(), false);
    std::string key;
    bool anyMapped = false;
    Value like;                                // tensor, na którym działa funkcja elementowa: wynik ma jego kształt
    auto shaped = [&](const Value& m) { return like.isNone() ? m : tensorLike(I, m, like, d->ret ? d->ret->name : "f64"); };
    for (size_t i = 0; i < args.size(); i++) {
        const Param& p = d->params[i];
        if (p.kind != ParamKind::Normal || p.kwOnly) return interpret();
        JT t = JT::None;
        Rng rg;
        if (p.type && typeFromNode(p.type, t, rg)) {
            if (e->elementwise && isNum(t) && isTensor(args[i])) { like = args[i]; args[i] = tensorFlat(I, args[i]); }
            if (e->elementwise && isNum(t) && (isKind(args[i], Kind::Matrix) || isKind(args[i], Kind::List))) {
                if (isKind(args[i], Kind::List)) { Args la; la.pos.push_back(args[i]); args[i] = I.call(I.builtins->find(intern("mat"))->v, la); }
                mapped[i] = anyMapped = true;
            } else args[i] = I.coerce(args[i], p.type, e->f->closure, nameOf(p.name).c_str());
        } else if (p.type) t = JT::None;
        else t = runtimeType(args[i]);
        if (t == JT::None) {
            if (e->strict) I.raise("TypeError", "@jit(strict = true): parametr '" + nameOf(p.name) + "' funkcji '" + d->name + "' nie ma typu natywnego (liczby, bool, Matrix, List<f64>, List<int>)");
            e->lastStatus = "interpreter: parametr '" + nameOf(p.name) + "' nie ma typu natywnego";
            return interpret();
        }
        types[i] = t;
        key += sigChar(t);
        if (mapped[i]) key += '*';
    }
    auto it = e->variants.find(key);
    if (it == e->variants.end()) {
        Compiled c = build(I, e, types, mapped);
        e->lastStatus = c.ok ? "native" : "interpreter: " + c.why;
        if (!c.ok && e->strict) I.raise("TypeError", "@jit(strict = true): funkcji '" + d->name + "' nie można skompilować: " + c.why);
        it = e->variants.emplace(key, std::move(c)).first;
    }
    Compiled& c = it->second;
    if (!c.ok) {
        if (!anyMapped) return interpret();
        // funkcja elementowa bez kodu natywnego: element po elemencie w interpreterze
        MatrixObj* shape = nullptr;
        for (size_t i = 0; i < args.size(); i++) if (mapped[i]) {
            shape = as<MatrixObj>(args[i]);
            if (!shape->im.empty()) I.raise("TypeError", d->name + "(): funkcja elementowa — macierze zespolone nie są obsługiwane");
        }
        Value out = mkMatrix(shape->r, shape->c, 0);
        for (size_t k = 0; k < shape->d.size(); k++) {
            Args ea;
            for (size_t i = 0; i < args.size(); i++) ea.pos.push_back(mapped[i] ? Value::flt(as<MatrixObj>(args[i])->d[k]) : args[i]);
            Value r = I.callFunction(e->f, ea, nullptr);
            if (!r.isNum()) I.raise("TypeError", "funkcja elementowa '" + d->name + "' musi zwracać liczbę");
            as<MatrixObj>(out)->d[k] = r.isBool() ? r.b : r.num();
        }
        return shaped(out);
    }
    if (quickFits(*e, c, anyMapped)) e->quick = &c;
    CallState st{&I, {}};
    AxCtxH ctx{};
    ctx.host = &st;
    ctx.mat_new = hostMatNew;
    std::vector<AxValH> av(args.size() + 1), gv(c.globals.size() + 1);
    std::vector<ListBuf<double>> fbuf;
    std::vector<ListBuf<int64_t>> ibuf;
    fbuf.reserve(args.size() + c.globals.size());
    ibuf.reserve(args.size());
    for (size_t i = 0; i < args.size(); i++)
        if (!marshal(args[i], mapped[i] ? JT::Mat : c.pt[i], av[i], fbuf, ibuf)) return interpret();
    for (size_t i = 0; i < c.globals.size(); i++) {
        auto* var = c.globals[i].env->find(c.globals[i].name);
        if (!var || !marshal(var->v, c.globals[i].t, gv[i], fbuf, ibuf)) return interpret();
    }
    AxValH rv{};
    Value mapOut;
    if (anyMapped) {
        MatrixObj* shape = nullptr;
        for (size_t i = 0; i < args.size(); i++) {
            if (!mapped[i]) continue;
            auto* m = as<MatrixObj>(args[i]);
            if (!m->im.empty()) I.raise("TypeError", d->name + "(): funkcja elementowa — macierze zespolone nie są obsługiwane");
            if (shape && (shape->r != m->r || shape->c != m->c)) I.raise("ValueError", d->name + "(): macierze argumentów mają różne wymiary");
            shape = m;
        }
        mapOut = mkMatrix(shape->r, shape->c, 0);
        auto* mo = as<MatrixObj>(mapOut);
        rv.m.d = mo->d.data(); rv.m.r = mo->r; rv.m.c = mo->c; rv.m.h = mo;
    }
    int rc = (anyMapped ? c.mapFn : c.fn)(&ctx, gv.data(), av.data(), &rv);
    // listy: zmienione elementy wracają do obiektu
    size_t fi = 0, ii = 0;
    for (size_t i = 0; i < args.size(); i++) {
        if (c.pt[i] == JT::ArrF && !mapped[i]) {
            auto& items = as<ListObj>(args[i])->items;
            auto& buf = fbuf[fi++];
            for (size_t k = 0; k < items.size() && k < buf.n; k++) if (items[k].num() != buf.p[k]) items[k] = Value::flt(buf.p[k]);
        } else if (c.pt[i] == JT::ArrI) {
            auto& items = as<ListObj>(args[i])->items;
            auto& buf = ibuf[ii++];
            for (size_t k = 0; k < items.size() && k < buf.n; k++) if (items[k].i != buf.p[k]) items[k] = Value::integer(buf.p[k]);
        }
    }
    if (rc) I.raise(errorClass(rc), ctx.msg);
    if (anyMapped) {
        if (c.ret == JT::Bool) as<MatrixObj>(mapOut)->isBool = true;
        return shaped(mapOut);
    }
    switch (c.ret) {
        case JT::Bool: return Value::boolean(rv.i != 0);
        case JT::I64: return Value::integer(rv.i);
        case JT::F64: return Value::flt(rv.f);
        case JT::Mat: {
            for (auto& m : st.created) if (m.o.get() == rv.m.h) return m;
            for (auto& m : args) if (m.isObj() && m.o.get() == rv.m.h) return m;
            for (auto& g : c.globals) if (auto* var = g.env->find(g.name)) if (var->v.isObj() && var->v.o.get() == rv.m.h) return var->v;
            I.raise("RuntimeError", "kod natywny zwrócił nieznaną macierz");
        }
        default: return Value();
    }
}

// @jit / @aot / @parallel / @elementwise jako dekoratory: z opcjami lub bez.
Value makeJit(Interp& I, const Value& fn, const std::string& kind, bool strict, bool check, bool fast) {
    if (!isKind(fn, Kind::Function)) {
        if (entryOf(fn)) return fn;
        I.raise("TypeError", "@" + kind + " można zastosować tylko do funkcji");
    }
    auto* f = as<FunctionObj>(fn);
    if (f->decl->isMethod || f->decl->isAsync || f->decl->hasYield || f->decl->noBody) {
        if (strict) I.raise("TypeError", "@" + kind + "(strict = true): metody, funkcje async i generatory nie są kompilowane natywnie (użyj 'fun')");
        return fn;   // wykonywane w interpreterze
    }
    auto e = std::make_unique<JitEntry>();
    e->fnVal = fn;
    e->f = f;
    e->strict = strict || kind == "aot";
    e->check = check;
    e->fast = fast;
    e->elementwise = kind == "parallel" || kind == "elementwise";
    g_entries.push_back(std::move(e));
    JitEntry* raw = g_entries.back().get();
    auto b = makeObj<BuiltinObj>(f->decl->name, jitInvoke);
    b->data = Value::integer((int64_t)g_entries.size() - 1);
    if (kind == "aot") {   // kompilacja od razu, przy definicji (wymaga pełnych adnotacji typów)
        std::vector<JT> types;
        std::vector<bool> mapped(f->decl->params.size(), false);
        std::string key;
        for (auto& p : f->decl->params) {
            JT t = JT::None;
            Rng rg;
            if (!p.type || !typeFromNode(p.type, t, rg)) I.raise("TypeError", "@aot: parametr '" + nameOf(p.name) + "' funkcji '" + f->decl->name + "' wymaga adnotacji typu natywnego");
            types.push_back(t);
            key += sigChar(t);
        }
        Compiled c = build(I, raw, types, mapped);
        raw->lastStatus = c.ok ? "native" : "interpreter: " + c.why;
        if (!c.ok) I.raise("TypeError", "@aot: funkcji '" + f->decl->name + "' nie można skompilować: " + c.why);
        raw->variants.emplace(key, std::move(c));
    }
    return Value::obj(b);
}

Value jitDecorator(Interp& I, Value self, Args& a) {
    std::string kind = as<StrObj>(self)->s;
    if (a.pos.size() == 1 && a.kw.empty()) return makeJit(I, a.pos[0], kind, false, true, false);
    if (!a.pos.empty()) I.raise("TypeError", "@" + kind + ": opcje podaje się przez nazwę, np. @" + kind + "(strict = true)");
    bool strict = false, check = true, fast = false;
    for (auto& kv : a.kw) {
        const std::string& k = nameOf(kv.first);
        if (k == "strict") strict = I.truthy(kv.second);
        else if (k == "check") check = I.truthy(kv.second);
        else if (k == "fast") fast = I.truthy(kv.second);
        else I.raise("TypeError", "@" + kind + ": nieznana opcja '" + k + "' (strict, check, fast)");
    }
    auto b = makeObj<BuiltinObj>(kind, [](Interp& I2, Value s, Args& b2) -> Value {
        argCount(I2, b2, 1, 1, "dekorator");
        auto* t = as<TupleObj>(s);
        return makeJit(I2, b2.pos[0], as<StrObj>(t->items[0])->s, t->items[1].b, t->items[2].b, t->items[3].b);
    });
    b->data = mkTuple({mkStr(kind), Value::boolean(strict), Value::boolean(check), Value::boolean(fast)});
    return Value::obj(b);
}

Value jitStatus(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "jit_status");
    JitEntry* e = entryOf(a.pos[0]);
    if (cudaFunction(a.pos[0])) return mkStr(tr("cuda: kernel uruchamiany przez cuda.launch"));
    if (!e) return mkStr(tr("interpreter: funkcja bez @jit"));
    return mkStr(tr(e->lastStatus));
}

}   // namespace

void installJit(Interp& I, const EnvRef& builtins) {
    (void)I;
    for (const char* k : {"jit", "aot", "parallel_fn", "elementwise"}) {
        auto b = makeObj<BuiltinObj>(k, jitDecorator);
        b->data = mkStr(std::string(k) == "parallel_fn" ? "parallel" : k);
        builtins->define(intern(k), Value::obj(b));
    }
    // teksty modułów z lib/ w języku komunikatów
    builtins->define(intern("_tr"), mkBuiltin("_tr", [](Interp& I, Value, Args& a) { argCount(I, a, 2, 2, "_tr"); return a.pos[langEnglish() ? 1 : 0]; }));
    builtins->define(intern("jit_status"), mkBuiltin("jit_status", jitStatus));
}

} // namespace ax
