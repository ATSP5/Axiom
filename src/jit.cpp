// Axiom — @jit / @aot / @inline / @parallel: kompilacja typowanych funkcji do kodu natywnego.
// Funkcja jest analizowana (wnioskowanie typów zmiennych lokalnych), tłumaczona na C++ i kompilowana
// kompilatorem systemowym (MSVC cl / c++) do biblioteki w katalogu .axcache; kolejne uruchomienia
// korzystają z pamięci podręcznej. Konstrukcje spoza typowanego podzbioru (obiekty, teksty, wyjątki...)
// powodują wykonanie funkcji w interpreterze — zachowanie programu się nie zmienia.
// Typy natywne: bool, int (64 bity), float (f64), Matrix, List<f64>, List<int>.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "interp.h"
#include "tools.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include "pool.h"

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
union AxValH { int64_t i; double f; AxMatH m; AxArrH a; };
// Kontekst wywołania: błąd (kod + komunikat), dane hosta i usługi hosta dla kodu natywnego (C++ i LLVM):
// tworzenie macierzy, zgłaszanie błędu (bezpieczne wątkowo), pula wątków (etap 4), funkcje matematyczne.
struct AxCtxH;
using AxBodyH = void (*)(void* env, int64_t k0, int64_t k1, int32_t chunk);
struct AxCtxH {
    int err; char msg[256]; void* host;
    void (*mat_new)(AxCtxH*, int64_t, int64_t, double, AxMatH*);
    void (*raise)(AxCtxH*, int32_t kind, const char* fmt, int64_t a);
    int32_t (*nthreads)(AxCtxH*, int64_t n);
    void (*parfor)(AxCtxH*, int64_t n, int32_t chunks, AxBodyH body, void* env);
    double (*const* math1)(double);
    double (*const* math2)(double, double);
};
using JitFnPtr = int (*)(AxCtxH*, const AxValH*, const AxValH*, AxValH*);

const char* kPrelude1 = R"AXP(
#include <cstdint>
#include <cmath>
#include <cstring>
#include <cstdio>
#ifdef AX_PARALLEL
#include <vector>
#include <atomic>
#include <type_traits>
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
union AxVal { int64_t i; double f; AxMat m; AxArrF af; AxArrI ai; };
struct AxCtx;
typedef void (*AxBody)(void*, int64_t, int64_t, int32_t);
struct AxCtx { int err; char msg[256]; void* host; void (*mat_new)(AxCtx*, int64_t, int64_t, double, AxMat*);
               void (*raise)(AxCtx*, int32_t, const char*, int64_t); int32_t (*nthreads)(AxCtx*, int64_t);
               void (*parfor)(AxCtx*, int64_t, int32_t, AxBody, void*); double (*const* math1)(double); double (*const* math2)(double, double); };
struct AxErr { int kind; char msg[256]; };
[[noreturn]] static void ax_throw(int kind, const char* fmt, long long a = 0) { AxErr e; e.kind = kind; snprintf(e.msg, sizeof e.msg, fmt, a); throw e; }
static inline double ax_div(double a, double b) { if (b == 0) ax_throw(1, "dzielenie przez zero"); return a / b; }
static inline int64_t ax_floordiv(int64_t a, int64_t b) { if (b == 0) ax_throw(1, "dzielenie całkowite przez zero"); int64_t q = a / b; if ((a % b != 0) && ((a < 0) != (b < 0))) q--; return q; }
static inline double ax_ffloordiv(double a, double b) { if (b == 0) ax_throw(1, "dzielenie całkowite przez zero"); return std::floor(a / b); }
static inline int64_t ax_mod(int64_t a, int64_t b) { if (b == 0) ax_throw(1, "modulo przez zero"); int64_t m = a % b; if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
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
static inline int64_t ax_len(const AxMat& m) { return (m.r == 1 || m.c == 1) ? m.r * m.c : m.r; }
static inline AxMat ax_newmat(AxCtx* ctx, int64_t r, int64_t c, double fill) { if (r < 0 || c < 0) ax_throw(3, "wymiary nie mogą być ujemne"); AxMat m; m.h = nullptr; ctx->mat_new(ctx, r, c, fill, &m); if (!m.h) ax_throw(6, "nie można utworzyć macierzy"); return m; }
#ifdef AX_PARALLEL
static inline int ax_nthreads(AxCtx* ctx, int64_t n) { return (int)ctx->nthreads(ctx, n); }
// parallel for: fragmenty zakresu wykonuje pula wątków hosta (Parallel Runtime); wyjątek z fragmentu
// jest zapamiętywany (pierwszy wygrywa) i zgłaszany po zakończeniu pętli
template <class F> struct AxParEnv { F* body; AxErr err; std::atomic<bool> failed{false}; };
template <class F> static void ax_par_tramp(void* p, int64_t k0, int64_t k1, int32_t chunk) {
    auto* e = (AxParEnv<F>*)p;
    if (e->failed.load(std::memory_order_relaxed)) return;
    try { (*e->body)(k0, k1, (int)chunk); }
    catch (AxErr& x) { if (!e->failed.exchange(true)) e->err = x; }
    catch (...) { if (!e->failed.exchange(true)) { e->err.kind = 6; snprintf(e->err.msg, sizeof e->err.msg, "błąd w wątku parallel for"); } }
}
template <class F> static void ax_parfor(AxCtx* ctx, int64_t n, int T, F&& body) {
    if (T <= 1 || n < 2) { body((int64_t)0, n, 0); return; }
    using FB = typename std::remove_reference<F>::type;
    AxParEnv<FB> env;
    env.body = &body;
    env.err.kind = 0; env.err.msg[0] = 0;
    ctx->parfor(ctx, n, (int32_t)T, &ax_par_tramp<FB>, &env);
    if (env.failed) throw env.err;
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
        case 8: return "QueryError";
        default: return "RuntimeError";
    }
}
int errorKind(const std::string& cls) {
    for (int k = 1; k <= 8; k++) if (cls == errorClass(k) && k != 6) return k;
    if (cls == "RuntimeError" || cls == "Exception") return 6;
    return 0;
}

// ======================================================================= typy
enum class JT : uint8_t { None, Void, Bool, I64, F64, Mat, ArrF, ArrI };

struct Rng { bool on = false; int64_t lo = 0, hi = 0; std::string name; bool f32 = false; };

struct NotCompilable { std::string why; int line; };
[[noreturn]] void nope(Node* at, const std::string& why) { throw NotCompilable{why, at ? at->line : 0}; }

bool isNum(JT t) { return t == JT::Bool || t == JT::I64 || t == JT::F64; }
const char* ctype(JT t) {
    switch (t) {
        case JT::Void: return "void";
        case JT::Bool: return "bool";
        case JT::I64: return "int64_t";
        case JT::F64: return "double";
        case JT::Mat: return "AxMat";
        case JT::ArrF: return "AxArrF";
        case JT::ArrI: return "AxArrI";
        default: return "void";
    }
}
char sigChar(JT t) { return "?vbifmFI"[(int)t]; }

bool typeFromNode(TypeNode* t, JT& jt, Rng& rg) {
    if (!t || !t->alts.empty() || t->optional) return false;
    const std::string& n = t->name;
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
struct Ex { std::string c; JT t = JT::None; bool intLit = false; int64_t lit = 0; };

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
    bool changed = false, check = true, parallel = false;
    explicit TU(Interp& i) : I(i) {}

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
                if (!typeFromNode(p.type, t, rg)) nope(at, "typ parametru '" + nameOf(p.name) + "' funkcji '" + d->name + "'");
                JT a = args[i];
                bool ok = a == t || a == JT::None || (t == JT::F64 && a == JT::I64);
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
            else if (!typeFromNode(d->ret, f->ret, f->retRg)) nope(at, "typ wyniku funkcji '" + d->name + "'");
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
        if (to == JT::F64 && (e.t == JT::I64 || e.t == JT::Bool)) return Ex{"(double)(" + e.c + ")", JT::F64};
        if (to == JT::I64 && e.t == JT::Bool) return Ex{"(int64_t)(" + e.c + ")", JT::I64};
        nope(at, std::string("niejawna konwersja ") + ctype(e.t) + " -> " + ctype(to));
    }
    std::string truthy(const Ex& e, Node* at) {
        if (e.t == JT::Bool || e.t == JT::None) return e.c;
        if (e.t == JT::I64 || e.t == JT::F64) return "(" + e.c + " != 0)";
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
        else nope(e, "zmienna zewnętrzna '" + nameOf(e->name) + "' typu " + tu.I.typeName(v));
        int idx = tu.globalIndex(where, e->name, t);
        const char* field = t == JT::F64 ? ".f" : t == JT::Mat ? ".m" : ".i";
        std::string c = "G[" + std::to_string(idx) + "]" + field;
        if (t == JT::Bool) c = "(" + c + " != 0)";
        return Ex{c, t};
    }

    // ---- wyrażenia
    Ex arith(int op, Ex a, Ex b, Node* at) {
        if (a.t == JT::None || b.t == JT::None) return Ex{"0", JT::None};
        if (!isNum(a.t) || !isNum(b.t)) nope(at, std::string("operator '") + opName(op) + "' na macierzach / listach (w @jit tylko na liczbach)");
        bool fl = a.t == JT::F64 || b.t == JT::F64;
        auto I = [&](const Ex& x) { return x.t == JT::Bool ? "(int64_t)(" + x.c + ")" : x.c; };
        auto D = [&](const Ex& x) { return x.t == JT::F64 ? x.c : "(double)(" + x.c + ")"; };
        switch (op) {
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_EMUL: {
                const char* o = op == OP_ADD ? " + " : op == OP_SUB ? " - " : " * ";
                if (fl) return Ex{"(" + D(a) + o + D(b) + ")", JT::F64};
                return Ex{"(" + I(a) + o + I(b) + ")", JT::I64};
            }
            case OP_DIV: case OP_EDIV: return Ex{"ax_div(" + D(a) + ", " + D(b) + ")", JT::F64};
            case OP_FLOORDIV:
                if (fl) return Ex{"ax_ffloordiv(" + D(a) + ", " + D(b) + ")", JT::F64};
                return Ex{"ax_floordiv(" + I(a) + ", " + I(b) + ")", JT::I64};
            case OP_MOD:
                if (fl) return Ex{"ax_fmod(" + D(a) + ", " + D(b) + ")", JT::F64};
                return Ex{"ax_mod(" + I(a) + ", " + I(b) + ")", JT::I64};
            case OP_POW: case OP_EPOW:
                if (!fl) {
                    if (b.intLit && b.lit < 0) return Ex{"std::pow(" + D(a) + ", " + D(b) + ")", JT::F64};
                    if (b.intLit && b.lit == 2) return Ex{"(" + I(a) + " * " + I(a) + ")", JT::I64};
                    return Ex{"ax_ipow(" + I(a) + ", " + I(b) + ")", JT::I64};
                }
                if (b.intLit && b.lit == 2 && a.c.size() < 24) return Ex{"(" + D(a) + " * " + D(a) + ")", JT::F64};
                return Ex{"std::pow(" + D(a) + ", " + D(b) + ")", JT::F64};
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


    // ---- fuzja zapytań (etap 3): źródło.where(...).select(...)...agregat() -> jedna pętla w kodzie natywnym.
    // Źródła: List<f64>, List<int>, zakresy (a to b, range(...)); Matrix tylko dla sum / min / max bez etapów.
    // Etapy: where, select, take, skip, par, seq; agregaty: sum, count, min, max, average, any, all, first.
    // Z .par() (bez take / skip) fragmenty pętli wykonuje pula wątków, a wyniki częściowe są łączone.
    static bool queryStage(const std::string& m) { return m == "where" || m == "select" || m == "take" || m == "skip" || m == "par" || m == "seq"; }
    static bool queryAgg(const std::string& m) {
        return m == "sum" || m == "count" || m == "min" || m == "max" || m == "average" || m == "any" || m == "all" || m == "first";
    }
    // wartość lambdy x => wyrażenie dla argumentu `arg`; deklaracja parametru trafia do `pre`
    Ex applyLambda(Node* lam, const Ex& arg, std::string& pre, Node* at) {
        if (lam->k != NK::Lambda || !lam->fn || !lam->fn->exprBody || lam->fn->params.size() != 1 ||
            lam->fn->params[0].kind != ParamKind::Normal || lam->fn->params[0].deflt)
            nope(at, "w zapytaniu @jit argumentem musi być lambda jednoargumentowa z wyrażeniem (x => ...)");
        scopes.emplace_back();
        LVar* v = declare(lam, lam->fn->params[0].name);
        { JT nt = unify(v->t, arg.t == JT::Bool ? JT::Bool : arg.t, at); if (nt != v->t) { v->t = nt; tu.changed = true; } }
        if (v->t != JT::None && arg.t != JT::None) pre += std::string(ctype(v->t)) + " " + v->c + " = " + conv(arg, v->t, at).c + "; ";
        Ex r = expr(lam->fn->body);
        scopes.pop_back();
        if (arg.t == JT::None) r.t = JT::None;
        return r;
    }
    bool fuse(Node* e, Ex& out) {
        Node* cal = e->a;
        if (cal->k != NK::Attr || cal->flag) return false;
        std::string agg = nameOf(cal->name);
        if (!queryAgg(agg)) return false;
        std::vector<Node*> stages;
        Node* x = cal->a;
        while (x->k == NK::Call && x->a->k == NK::Attr && !x->a->flag && queryStage(nameOf(x->a->name))) { stages.push_back(x); x = x->a->a; }
        std::reverse(stages.begin(), stages.end());
        Node* src = x;
        if (src->k == NK::Name && !lookup(src->name)) {
            EnvRef w;
            Value v;
            if (findOuter(src->name, w, v) && isKind(v, Kind::Module)) return false;
        }
        for (Node* a : e->list) if (a->k != NK::ArgPos) nope(e, "argumenty nazwane w zapytaniu @jit");
        // źródło
        std::string setup, elem, n;
        JT et = JT::None;
        bool isRange = src->k == NK::Range || (src->k == NK::Call && src->a->k == NK::Name && nameOf(src->a->name) == "range" && !lookup(src->a->name));
        if (isRange) {
            if (src->k == NK::Range) {
                if (!src->flag) nope(e, "zakres bez końca w zapytaniu");
                Ex a = expr(src->a), b = expr(src->b);
                Ex st = src->c ? expr(src->c) : Ex{ilit(1), JT::I64, true, 1};
                for (auto* q : {&a, &b, &st}) { if (q->t == JT::None) { out = Ex{"0", JT::None}; return true; } if (!isNum(q->t)) nope(e, "granice zakresu muszą być liczbami"); }
                if (a.t == JT::F64 || b.t == JT::F64 || st.t == JT::F64) {
                    setup = "const double lo_ = " + conv(a, JT::F64, e).c + ", hi_ = " + conv(b, JT::F64, e).c + ", st_ = " + conv(st, JT::F64, e).c +
                            "; const int64_t n_ = ax_frange_n(lo_, hi_, st_); ";
                    elem = "ax_frange_x(lo_, hi_, st_, k_, n_)";
                    et = JT::F64;
                } else {
                    setup = "const int64_t lo_ = " + conv(a, JT::I64, e).c + ", st_ = " + conv(st, JT::I64, e).c + "; const int64_t n_ = ax_count_incl(lo_, " +
                            conv(b, JT::I64, e).c + ", st_); ";
                    elem = "(lo_ + k_ * st_)";
                    et = JT::I64;
                }
            } else {
                std::vector<Ex> as_;
                for (Node* a : src->list) { if (a->k != NK::ArgPos) nope(e, "argumenty range()"); as_.push_back(expr(a->a)); }
                if (as_.empty() || as_.size() > 3) nope(e, "argumenty range()");
                for (auto& q : as_) { if (q.t == JT::None) { out = Ex{"0", JT::None}; return true; } q = conv(q, JT::I64, e); }
                setup = "const int64_t lo_ = " + (as_.size() == 1 ? ilit(0) : as_[0].c) + ", st_ = " + (as_.size() == 3 ? as_[2].c : ilit(1)) +
                        "; const int64_t n_ = ax_count_excl(lo_, " + (as_.size() == 1 ? as_[0].c : as_[1].c) + ", st_); ";
                elem = "(lo_ + k_ * st_)";
                et = JT::I64;
            }
        } else {
            Ex s = expr(src);
            if (s.t == JT::None) { out = Ex{"0", JT::None}; return true; }
            if (s.t == JT::ArrF || s.t == JT::ArrI) {
                setup = std::string("const ") + ctype(s.t) + " src_ = " + s.c + "; const int64_t n_ = src_.n; ";
                elem = "src_.p[k_]";
                et = s.t == JT::ArrF ? JT::F64 : JT::I64;
            } else if (s.t == JT::Mat) {
                if (!stages.empty() || (agg != "sum" && agg != "min" && agg != "max") || !e->list.empty()) nope(e, "zapytanie na macierzy (w @jit: A.sum(), A.min(), A.max())");
                setup = "const AxMat src_ = " + s.c + "; const int64_t n_ = src_.r * src_.c; ";
                elem = "src_.d[k_]";
                et = JT::F64;
            } else return false;
        }
        // etapy
        bool par = false, positional = false;
        std::string pre = setup, loop;   // loop: treść pętli przed krokiem agregatu
        Ex cur{"v0_", et};
        loop = std::string(ctype(et)) + " v0_ = " + elem + "; ";
        int sel = 0;
        for (Node* st : stages) {
            std::string m = nameOf(st->a->name);
            if (m == "par") { if (!st->list.empty()) nope(e, ".par(...) z opcjami w @jit"); par = true; continue; }
            if (m == "seq") { par = false; continue; }
            if (st->list.size() != 1 || st->list[0]->k != NK::ArgPos) nope(e, m + "() wymaga jednego argumentu");
            Node* arg = st->list[0]->a;
            if (m == "take" || m == "skip") {
                positional = true;
                Ex c = expr(arg);
                if (c.t == JT::None) { out = Ex{"0", JT::None}; return true; }
                std::string var = fresh(m == "take" ? "tk" : "sk");
                pre += "const int64_t " + var + " = " + conv(c, JT::I64, e).c + "; int64_t " + var + "c = 0; ";
                if (m == "take") loop += "if (" + var + "c >= " + var + ") break; " + var + "c++; ";
                else loop += "if (" + var + "c < " + var + ") { " + var + "c++; continue; } ";
                continue;
            }
            std::string lp;
            Ex r = applyLambda(arg, cur, lp, e);
            if (r.t == JT::None) { out = Ex{"0", JT::None}; return true; }
            loop += lp;
            if (m == "where") loop += "if (!(" + truthy(r, e) + ")) continue; ";
            else {
                if (!isNum(r.t)) nope(e, "select() w @jit musi dawać liczbę");
                std::string v = "v" + std::to_string(++sel) + "_";
                loop += std::string(ctype(r.t)) + " " + v + " = " + r.c + "; ";
                cur = Ex{v, r.t};
            }
        }
        if (par && positional) nope(e, "take / skip w zapytaniu równoległym (wykona interpreter)");
        if (par && agg == "first") par = false;   // first: kolejność ma znaczenie
        if (parDepth >= 0) par = false;           // wewnątrz parallel for: sekwencyjnie
        // agregat (opcjonalna lambda: selektor dla sum / min / max / average, predykat dla count / any / all / first)
        if (e->list.size() > 1) nope(e, agg + "() w @jit przyjmuje najwyżej jedną lambdę");
        if (agg == "all" && e->list.empty()) nope(e, "all() wymaga predykatu");
        Ex val = cur;
        std::string step;
        if (!e->list.empty()) {
            std::string lp;
            Ex r = applyLambda(e->list[0]->a, cur, lp, e);
            if (r.t == JT::None) { out = Ex{"0", JT::None}; return true; }
            loop += lp;
            if (agg == "sum" || agg == "min" || agg == "max" || agg == "average") {
                if (!isNum(r.t)) nope(e, agg + "() w @jit: selektor musi dawać liczbę");
                std::string v = "v" + std::to_string(++sel) + "_";
                loop += std::string(ctype(r.t)) + " " + v + " = " + r.c + "; ";
                val = Ex{v, r.t};
            } else if (agg == "all") step = "if (!(" + truthy(r, e) + ")) { r_ = false; break; } ";
            else loop += "if (!(" + truthy(r, e) + ")) continue; ";
        }
        if (!isNum(val.t)) nope(e, "zapytanie @jit na elementach nieliczbowych");
        JT vt = val.t == JT::Bool ? JT::I64 : val.t;
        std::string V = conv(val, vt, e).c, VT = ctype(vt);
        // stan agregatu: deklaracje (init), krok, łączenie wyniku fragmentu `p` (merge) i wynik
        struct St { std::string type, name, init; };
        std::vector<St> state;
        std::string merge, result;
        JT rt;
        if (agg == "sum") {
            state = {{VT, "s_", vt == JT::F64 ? "0.0" : "0"}};
            step = "s_ += " + V + "; ";
            merge = "s_ += P(s_); ";
            result = "return s_;";
            rt = vt;
        } else if (agg == "count") {
            state = {{"int64_t", "c_", "0"}};
            step = "c_++; ";
            merge = "c_ += P(c_); ";
            result = "return c_;";
            rt = JT::I64;
        } else if (agg == "average") {
            state = {{"double", "s_", "0.0"}, {"int64_t", "c_", "0"}};
            step = "s_ += (double)(" + V + "); c_++; ";
            merge = "s_ += P(s_); c_ += P(c_); ";
            result = "if (c_ == 0) ax_throw(3, \"average() pustej sekwencji\"); return s_ / (double)c_;";
            rt = JT::F64;
        } else if (agg == "min" || agg == "max") {
            const char* cmp = agg == "min" ? " < " : " > ";
            state = {{VT, "b_", vt == JT::F64 ? "0.0" : "0"}, {"bool", "h_", "false"}};
            std::string t = fresh("x");
            step = "{ const " + VT + " " + t + " = " + V + "; if (!h_ || " + t + cmp + "b_) { b_ = " + t + "; h_ = true; } } ";
            merge = "if (P(h_) && (!h_ || P(b_)" + std::string(cmp) + "b_)) { b_ = P(b_); h_ = true; } ";
            result = "if (!h_) ax_throw(3, \"" + agg + "() pustej sekwencji\"); return b_;";
            rt = vt;
        } else if (agg == "any") {
            state = {{"bool", "r_", "false"}};
            step = "r_ = true; break; ";
            merge = "r_ = r_ || P(r_); ";
            result = "return r_;";
            rt = JT::Bool;
        } else if (agg == "all") {
            state = {{"bool", "r_", "true"}};
            merge = "r_ = r_ && P(r_); ";
            result = "return r_;";
            rt = JT::Bool;
        } else {   // first
            state = {{VT, "f_", vt == JT::F64 ? "0.0" : "0"}, {"bool", "h_", "false"}};
            step = "f_ = " + V + "; h_ = true; break; ";
            result = "if (!h_) ax_throw(8, \"first(): brak pasującego elementu\"); return f_;";
            rt = vt;
        }
        std::string decl;
        for (auto& s : state) decl += s.type + " " + s.name + " = " + s.init + "; ";
        std::string body = "for (int64_t k_ = K0; k_ < K1; k_++) { " + loop + step + "} ";
        std::string c = "([&]() -> " + std::string(ctype(rt)) + " { " + pre;
        if (!par) {
            std::string b = body;
            b.replace(b.find("K0"), 2, "0");
            b.replace(b.find("K1"), 2, "n_");
            c += decl + b + result;
        } else {
            tu.parallel = true;
            c += "const int T_ = ax_nthreads(ctx, n_); ";
            for (auto& s : state) c += "std::vector<" + std::string(s.type == "bool" ? "char" : s.type) + "> p" + s.name + "((size_t)T_, " + s.init + "); ";
            std::string b = body;
            b.replace(b.find("K0"), 2, "k0_");
            b.replace(b.find("K1"), 2, "k1_");
            c += "ax_parfor(ctx, n_, T_, [&](int64_t k0_, int64_t k1_, int t_) { " + decl + b;
            for (auto& s : state) c += "p" + s.name + "[(size_t)t_] = " + s.name + "; ";
            c += "}); " + decl + "for (int t_ = 0; t_ < T_; t_++) { ";
            std::string mg = merge;
            for (auto& s : state) {
                std::string from = "P(" + s.name + ")", to = "p" + s.name + "[(size_t)t_]";
                for (size_t pos; (pos = mg.find(from)) != std::string::npos;) mg.replace(pos, from.size(), to);
            }
            c += mg + "} " + result;
        }
        out = Ex{c + " }())", rt};
        return true;
    }

    Ex call(Node* e) {
        if (Ex fused; fuse(e, fused)) return fused;
        Value fv = resolveCallee(e->a);
        std::vector<Node*> argn;
        for (Node* a : e->list) {
            if (a->k != NK::ArgPos) nope(e, "argumenty nazwane / rozpakowywane w @jit");
            argn.push_back(a->a);
        }
        std::string name;
        if (isKind(fv, Kind::Class)) name = as<ClassObj>(fv)->name;
        else if (isKind(fv, Kind::Builtin)) {
            if (JitEntry* je = entryOf(fv)) return userCall(entryFunction(je), argn, e);
            name = as<BuiltinObj>(fv)->name;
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
        std::string c = callee->cname + "(ctx, G";
        for (size_t i = 0; i < args.size(); i++) c += ", " + conv(args[i], callee->pt[i], e).c;
        c += ")";
        return Ex{c, callee->ret == JT::None ? JT::None : callee->ret};
    }

    Ex intrinsic(const std::string& n, const std::vector<Node*>& argn, Node* e) {
        auto need = [&](size_t lo, size_t hi) { if (argn.size() < lo || argn.size() > hi) nope(e, "liczba argumentów " + n + "()"); };
        auto num = [&](size_t i) { Ex x = expr(argn[i]); if (x.t != JT::None && !isNum(x.t)) nope(e, "argument " + n + "() musi być liczbą"); return x; };
        auto D = [&](const Ex& x) { return x.t == JT::F64 ? x.c : "(double)(" + x.c + ")"; };
        static const std::map<std::string, const char*> f1 = {
            {"sqrt", "ax_sqrt"}, {"sin", "std::sin"}, {"cos", "std::cos"}, {"tan", "std::tan"}, {"asin", "std::asin"}, {"acos", "std::acos"},
            {"atan", "std::atan"}, {"sinh", "std::sinh"}, {"cosh", "std::cosh"}, {"tanh", "std::tanh"}, {"exp", "std::exp"},
            {"log10", "ax_log10"}, {"log2", "ax_log2"}, {"fabs", "std::fabs"}};
        auto it = f1.find(n);
        if (it != f1.end()) { need(1, 1); Ex x = num(0); return Ex{std::string(it->second) + "(" + D(x) + ")", JT::F64}; }
        if (n == "log") {
            need(1, 2);
            Ex x = num(0);
            if (argn.size() == 2) { Ex b = num(1); return Ex{"(ax_log(" + D(x) + ") / ax_log(" + D(b) + "))", JT::F64}; }
            return Ex{"ax_log(" + D(x) + ")", JT::F64};
        }
        if (n == "floor" || n == "ceil" || n == "trunc") {
            need(1, 1);
            Ex x = num(0);
            if (x.t != JT::F64) return conv(x, JT::I64, e);
            return Ex{"ax_f2i(std::" + n + "(" + x.c + "))", JT::I64};
        }
        if (n == "isnan" || n == "isinf" || n == "isfinite") { need(1, 1); Ex x = num(0); return Ex{"std::" + n + "(" + D(x) + ")", JT::Bool}; }
        if (n == "degrees") { need(1, 1); Ex x = num(0); return Ex{"(" + D(x) + " * 180.0 / 3.14159265358979323846)", JT::F64}; }
        if (n == "radians") { need(1, 1); Ex x = num(0); return Ex{"(" + D(x) + " * 3.14159265358979323846 / 180.0)", JT::F64}; }
        if (n == "atan2" || n == "hypot" || n == "pow") { need(2, 2); Ex a = num(0), b = num(1); return Ex{"std::" + n + "(" + D(a) + ", " + D(b) + ")", JT::F64}; }
        if (n == "abs") {
            need(1, 1);
            Ex x = num(0);
            if (x.t == JT::F64) return Ex{"std::fabs(" + x.c + ")", JT::F64};
            std::string t = fresh("t");
            return Ex{"([&]{ int64_t " + t + " = " + conv(x, JT::I64, e).c + "; return " + t + " < 0 ? -" + t + " : " + t + "; }())", x.t == JT::None ? JT::None : JT::I64};
        }
        if (n == "min" || n == "max") {
            if (argn.size() < 2) nope(e, n + "() w @jit wymaga co najmniej dwóch liczb");
            Ex acc = num(0);
            for (size_t i = 1; i < argn.size(); i++) {
                Ex b = num(i);
                if (acc.t == JT::None || b.t == JT::None) { acc.t = JT::None; continue; }
                JT t = unify(acc.t == JT::Bool ? JT::I64 : acc.t, b.t == JT::Bool ? JT::I64 : b.t, e);
                std::string x = fresh("t"), y = fresh("t");
                acc = Ex{"([&]{ " + std::string(ctype(t)) + " " + x + " = " + conv(acc, t, e).c + ", " + y + " = " + conv(b, t, e).c + "; return " + y +
                         (n == "min" ? " < " : " > ") + x + " ? " + y + " : " + x + "; }())", t};
            }
            return acc;
        }
        if (n == "int") {
            need(1, 1);
            Ex x = num(0);
            if (x.t == JT::F64) return Ex{"ax_f2i(std::trunc(" + x.c + "))", JT::I64};
            return conv(x, JT::I64, e);
        }
        if (n == "float") { need(1, 1); Ex x = num(0); return x.t == JT::None ? x : Ex{D(x), JT::F64}; }
        if (n == "bool") { need(1, 1); Ex x = num(0); return x.t == JT::None ? x : Ex{truthy(x, e), JT::Bool}; }
        if (n == "len") {
            need(1, 1);
            Ex x = expr(argn[0]);
            if (x.t == JT::Mat) return Ex{"ax_len(" + x.c + ")", JT::I64};
            if (x.t == JT::ArrF || x.t == JT::ArrI) return Ex{x.c + ".n", JT::I64};
            if (x.t == JT::None) return Ex{"0", JT::None};
            nope(e, "len() liczby");
        }
        if (n == "zeros" || n == "ones") {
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

    Ex index(Node* e) {
        Ex base = expr(e->a);
        for (Node* k : e->list) if (k->k == NK::Slice) nope(e, "wycinki w @jit");
        if (base.t == JT::None) { for (Node* k : e->list) expr(k); return Ex{"0", JT::None}; }
        if (base.t == JT::Mat) {
            if (e->list.size() == 2) {
                Ex i = conv(expr(e->list[0]), JT::I64, e), j = conv(expr(e->list[1]), JT::I64, e);
                return Ex{"ax_at2(" + base.c + ", " + i.c + ", " + j.c + ")", JT::F64};
            }
            if (e->list.size() == 1) { Ex i = conv(expr(e->list[0]), JT::I64, e); return Ex{"ax_at1(" + base.c + ", " + i.c + ")", JT::F64}; }
            nope(e, "macierz ma 2 wymiary");
        }
        if (base.t == JT::ArrF || base.t == JT::ArrI) {
            if (e->list.size() != 1) nope(e, "lista ma jeden indeks");
            Ex i = conv(expr(e->list[0]), JT::I64, e);
            return Ex{"ax_el(" + base.c + ", " + i.c + ")", base.t == JT::ArrF ? JT::F64 : JT::I64};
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
                if (e->s == "f32" || e->s == "f16" || e->s == "bf16") return Ex{flit((double)(float)e->fval), JT::F64};
                return Ex{flit(e->fval), JT::F64};
            case NK::True: return Ex{"true", JT::Bool};
            case NK::False: return Ex{"false", JT::Bool};
            case NK::Name: return nameRef(e);
            case NK::Unary: {
                Ex a = expr(e->a);
                if (a.t == JT::None) return a;
                if (!isNum(a.t)) nope(e, "operator jednoargumentowy na macierzy / liście");
                if (e->op == OP_NEG) return a.t == JT::Bool ? Ex{"(-(int64_t)(" + a.c + "))", JT::I64} : Ex{"(-" + a.c + ")", a.t};
                if (e->op == OP_POS) return a.t == JT::Bool ? conv(a, JT::I64, e) : a;
                if (a.t == JT::F64) nope(e, "operator '~' na liczbie zmiennoprzecinkowej");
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
                    if (i > 0) c += "if (!" + arith(e->names[i - 1], ops.back(), Ex{t, x.t}, e).c + ") return false; ";
                    ops.push_back(Ex{t, x.t});
                }
                return Ex{c + "return true; }())", JT::Bool};
            }
            case NK::Binary: return arith(e->op, expr(e->a), expr(e->b), e);
            case NK::Ternary: {
                Ex c = expr(e->b, true), a = expr(e->a), b = expr(e->c);
                JT t = unify(a.t, b.t, e);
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
                        if (it != mod->natives.end() && it->second.isFloat()) return Ex{flit(it->second.f), JT::F64};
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
            JT nt = unify(v->t, rhs.t, at);
            if (nt != v->t) { v->t = nt; tu.changed = true; }
        }
        if (v->t == JT::None) { if (!dry) nope(at, "nie można ustalić typu zmiennej '" + nameOf(name) + "'"); return; }
        std::string val = withRange(conv(rhs, v->t, at).c, v->t, v->rg);
        line((isNew ? std::string(ctype(v->t)) + " " : std::string()) + v->c + " = " + val + ";");
    }

    std::string lvalue(Node* t, JT& elem) {
        Ex x = index(t);
        elem = x.t;
        return x.c;
    }

    void assignTarget(Node* site, Node* t, Ex rhs) {
        if (t->k == NK::Name) { assignName(site, t->name, rhs, t); return; }
        if (t->k == NK::Index) {
            JT et;
            std::string lv = lvalue(t, et);
            if (et == JT::None || rhs.t == JT::None) return;
            line(lv + " = " + conv(rhs, et, t).c + ";");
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

    struct LoopRange { bool isFloat = false, isArr = false; std::string lo, st, n, hi, arr; JT elem = JT::I64; };
    LoopRange rangeOf(Node* it, Node* at) {
        LoopRange r;
        if (it->k == NK::Range) {
            Ex a = expr(it->a), b = expr(it->b);
            Ex s = it->c ? expr(it->c) : Ex{ilit(1), JT::I64, true, 1};
            if (!it->flag) nope(at, "zakres bez końca");
            for (auto* x : {&a, &b, &s}) if (x->t != JT::None && !isNum(x->t)) nope(at, "granice zakresu muszą być liczbami");
            std::string lo = fresh("lo"), st = fresh("st"), n = fresh("n");
            if (a.t == JT::F64 || b.t == JT::F64 || s.t == JT::F64) {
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
        if (x.t == JT::ArrF || x.t == JT::ArrI) {
            std::string a = fresh("arr");
            line(std::string("const ") + ctype(x.t) + " " + a + " = " + x.c + ";");
            r.isArr = true; r.arr = a; r.n = a + ".n"; r.elem = x.t == JT::ArrF ? JT::F64 : JT::I64;
            return r;
        }
        if (x.t == JT::None) { r.n = "0"; r.lo = "0"; r.st = "1"; r.elem = JT::None; return r; }
        nope(at, "pętla for po tym typie (w @jit: zakresy 'a to b', range(...) i listy liczb)");
    }
    std::string loopValue(const LoopRange& r, const std::string& k) {
        if (r.isArr) return r.arr + ".p[" + k + "]";
        if (r.isFloat) return "ax_frange_x(" + r.lo + ", " + r.hi + ", " + r.st + ", " + k + ", " + r.n + ")";
        return "(" + r.lo + " + " + k + " * " + r.st + ")";
    }

    void forStmt(Node* s) {
        if (s->name >= 0) nope(s, "etykiety pętli w @jit");
        if (s->d) nope(s, "for ... else w @jit");
        if (s->a->k != NK::Name) nope(s, "rozpakowanie w nagłówku for");
        line("{");
        ind++;
        scopes.emplace_back();
        LoopRange r = rangeOf(s->b, s);
        std::string k = fresh("k");
        if (!s->flag) {
            line("for (int64_t " + k + " = 0; " + k + " < " + r.n + "; " + k + "++) {");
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
        } else {
            // parallel for: iteracje rozdzielane na wątki; zmienne redukcji mają kopie na wątek
            if (parDepth >= 0) nope(s, "zagnieżdżone parallel for");
            tu.parallel = true;
            std::string T = fresh("T");
            line("const int " + T + " = ax_nthreads(ctx, " + r.n + ");");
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
            line("ax_parfor(ctx, " + r.n + ", " + T + ", [&](int64_t " + k0 + ", int64_t " + k1 + ", int " + tid + ") {");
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
            line("for (int64_t " + k + " = " + k0 + "; " + k + " < " + k1 + "; " + k + "++) {");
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
                    Ex rhs = expr(s->b);
                    if (et == JT::None || rhs.t == JT::None) return;
                    std::string r = fresh("ref");
                    line("{ auto& " + r + " = " + lv + "; " + r + " = " + conv(arith(s->op, Ex{r, et}, rhs, s), et, s).c + "; }");
                    return;
                }
                nope(s, "cel przypisania złożonego");
            }
            case NK::Decl: {
                JT t = JT::None;
                Rng rg;
                if (!typeFromNode(s->type, t, rg)) nope(s, "typ zmiennej '" + nameOf(s->name) + "' (w @jit: liczby, bool, Matrix)");
                if (t == JT::ArrF || t == JT::ArrI) nope(s, "lokalna lista w @jit (listy tylko jako parametry)");
                Ex init;
                bool has = s->a != nullptr;
                if (has) init = conv(expr(s->a), t, s);
                else if (t == JT::Mat) nope(s, "deklaracja macierzy bez wartości");
                LVar* v = declare(s, s->name);
                v->t = t; v->rg = rg; v->fixed = true;
                line(std::string(ctype(t)) + " " + v->c + " = " + (has ? withRange(init.c, t, rg) : std::string(t == JT::F64 ? "0.0" : t == JT::Bool ? "false" : "0")) + ";");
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

std::string signature(const Fn& f) {
    std::string s = std::string(f.forceInline ? "AX_INLINE " : "static ") + ctype(f.ret) + " " + f.cname + "(AxCtx* ctx, const AxVal* G";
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
    std::string cmd = tool.cxx + " -std=c++17 -O2 " + (fast ? "-ffast-math " : "") + "-shared -fPIC -o '" + tmpLib + "' '" + cpp + "' -lpthread";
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

#include "jit_llvm.inl"

// ======================================================================= funkcje @jit w czasie wykonania
struct Compiled {
    bool ok = false;
    std::string why;
    std::string backend;    // "llvm-orc", "llvm-clang", "c++"
    std::string llvmNote;   // dlaczego nie LLVM (gdy użyto backendu C++)
    JitFnPtr fn = nullptr, mapFn = nullptr;
    std::vector<JT> pt;
    JT ret = JT::Void;
    std::vector<Global> globals;
};

struct JitEntry {
    Value fnVal;
    FunctionObj* f = nullptr;
    bool strict = false, check = true, fast = false, elementwise = false;
    std::string backend;   // preferencja z @jit(backend = ...): "", "llvm", "c++"
    std::map<std::string, Compiled> variants;
    std::vector<JT> lastTypes;
    std::vector<bool> lastMapped;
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

// ---- usługi hosta dla kodu natywnego (wspólne dla backendów C++ i LLVM)
std::mutex g_raiseMu;
void hostRaise(AxCtxH* ctx, int32_t kind, const char* fmt, int64_t a) {
    std::lock_guard<std::mutex> g(g_raiseMu);
    if (ctx->err) return;   // pierwszy błąd wygrywa (także z wielu wątków parallel for)
    std::snprintf(ctx->msg, sizeof ctx->msg, fmt, (long long)a);
    ctx->err = kind ? kind : 6;
}
int32_t hostNThreads(AxCtxH*, int64_t n) { return (int32_t)pool::chunksFor(n); }
void hostParfor(AxCtxH*, int64_t n, int32_t chunks, AxBodyH body, void* env) {
    pool::parallelFor(n, chunks, [&](int64_t k0, int64_t k1, int c) { body(env, k0, k1, (int32_t)c); });
}
// kolejność musi odpowiadać tablicom w generatorze LLVM (kMath1 / kMath2)
double (*const g_math1[])(double) = {
    [](double x) { return std::sin(x); },  [](double x) { return std::cos(x); },  [](double x) { return std::tan(x); },
    [](double x) { return std::asin(x); }, [](double x) { return std::acos(x); }, [](double x) { return std::atan(x); },
    [](double x) { return std::sinh(x); }, [](double x) { return std::cosh(x); }, [](double x) { return std::tanh(x); },
    [](double x) { return std::exp(x); },  [](double x) { return std::log(x); },  [](double x) { return std::log10(x); },
    [](double x) { return std::log2(x); }, [](double x) { return std::floor(x); }, [](double x) { return std::ceil(x); },
    [](double x) { return std::trunc(x); }};
double (*const g_math2[])(double, double) = {
    [](double a, double b) { return std::fmod(a, b); }, [](double a, double b) { return std::pow(a, b); },
    [](double a, double b) { return std::atan2(a, b); }, [](double a, double b) { return std::hypot(a, b); }};
void initCtx(AxCtxH& ctx, void* host) {
    ctx = AxCtxH{};
    ctx.host = host;
    ctx.mat_new = hostMatNew;
    ctx.raise = hostRaise;
    ctx.nthreads = hostNThreads;
    ctx.parfor = hostParfor;
    ctx.math1 = g_math1;
    ctx.math2 = g_math2;
}

JT runtimeType(const Value& v) {
    if (v.isBool()) return JT::Bool;
    if (v.isInt()) return JT::I64;
    if (v.isFloat()) return JT::F64;
    if (isKind(v, Kind::Matrix)) return JT::Mat;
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

std::string backendPreference(JitEntry* e) {
    std::string p = e && !e->backend.empty() ? e->backend : "";
    if (p.empty()) if (const char* b = std::getenv("AXIOM_BACKEND")) p = b;
    for (auto& ch : p) ch = (char)std::tolower((unsigned char)ch);
    if (p == "cxx" || p == "cpp" || p == "msvc") p = "c++";
    if (p != "llvm" && p != "c++") p = "auto";
    return p;
}
bool llvmUsable() { return llvmApi().ok || !clangPath().empty(); }

bool tryLlvm(Interp& I, TU& tu, Fn* root, const std::vector<bool>& mapped, bool anyMapped, const std::string& title, Compiled& c, std::string& why) {
    if (!llvmUsable()) { why = llvmApi().why; return false; }
    std::string ir, sfx;
    try {
        ir = llvmModule(tu, root, mapped, title, sfx);
    } catch (NotCompilable& nc) {
        why = "LLVM: " + nc.why + (nc.line ? " (linia " + std::to_string(nc.line) + ")" : "");
        return false;
    }
    if (std::getenv("AXIOM_JIT_KEEP")) writeAllFile(toUtf8(fs::u8path(jitCacheDir(I)) / ("axllvm_" + sfx + ".ll")), ir);
    std::vector<std::string> names{"axj_entry_" + sfx};
    if (anyMapped) names.push_back("axj_map_" + sfx);
    std::vector<void*> addr;
    std::string err;
    if (llvmApi().ok && llvmOrcCompile(ir, sfx, names, addr, err)) c.backend = "llvm-orc";
    else {
        std::string lib, err2;
        if (!llvmClangCompile(I, ir, lib, err2)) { why = err.empty() ? err2 : err + "; " + err2; return false; }
        void* h = loadNativeLibrary(lib);
        if (!h) { why = "nie można załadować " + lib; return false; }
        addr.clear();
        for (auto& n : names) addr.push_back(nativeSymbol(h, n));
        c.backend = "llvm-clang";
    }
    for (void* a : addr) if (!a) { why = "brak punktu wejścia w module LLVM"; return false; }
    c.fn = (JitFnPtr)addr[0];
    if (anyMapped) c.mapFn = (JitFnPtr)addr[1];
    c.pt = root->pt;
    c.ret = root->ret;
    c.globals = tu.globals;
    c.ok = true;
    return true;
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
        // backend LLVM (etap 2): ORC w procesie albo clang; przy braku LLVM lub nieobsługiwanej konstrukcji — C++
        std::string pref = backendPreference(e);
        if (pref != "c++") {
            std::string why;
            if (tryLlvm(I, tu, root, mapped, anyMapped, e->f->decl->name, c, why)) return c;
            c.llvmNote = why;
            if (pref == "llvm" && !cxxAvailable()) { c.why = why; return c; }
        }
        c.backend = "c++";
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
                    default: s += "a[" + std::to_string(i) + "].ai"; break;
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
            default: src += "r->m = " + callc + ";"; break;
        }
        src += "\n    return 0;\n    AX_CATCH\n}\n";
        if (anyMapped) {
            src += "AX_EXPORT int axj_map(AxCtx* ctx, const AxVal* G, const AxVal* a, AxVal* r) {\n    AX_TRY\n"
                   "    const int64_t n = r->m.r * r->m.c;\n    const int T = n < 2048 ? 1 : ax_nthreads(ctx, n);\n"
                   "    ax_parfor(ctx, n, T, [&](int64_t k0, int64_t k1, int) { for (int64_t k = k0; k < k1; k++) r->m.d[k] = (double)" +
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

bool marshal(const Value& v, JT t, AxValH& out, std::vector<std::vector<double>>& fbuf, std::vector<std::vector<int64_t>>& ibuf) {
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
            fbuf.emplace_back();
            for (auto& x : as<ListObj>(v)->items) { if (!x.isNum()) return false; fbuf.back().push_back(x.num()); }
            out.a.p = fbuf.back().data(); out.a.n = (int64_t)fbuf.back().size();
            return true;
        }
        case JT::ArrI: {
            if (!isKind(v, Kind::List)) return false;
            ibuf.emplace_back();
            for (auto& x : as<ListObj>(v)->items) { if (!x.isInt()) return false; ibuf.back().push_back(x.i); }
            out.a.p = ibuf.back().data(); out.a.n = (int64_t)ibuf.back().size();
            return true;
        }
        default: return false;
    }
}

Value jitInvoke(Interp& I, Value self, Args& a) {
    JitEntry* e = g_entries[(size_t)self.i].get();
    FuncDecl* d = e->f->decl;
    auto interpret = [&]() { return I.callFunction(e->f, a, nullptr); };
    if (!a.kw.empty() || g_debugHook || a.pos.size() != d->params.size()) return interpret();
    // typy parametrów: z adnotacji (po sprawdzeniu / konwersji jak w interpreterze) albo z wartości
    std::vector<Value> args = a.pos;
    std::vector<JT> types(args.size());
    std::vector<bool> mapped(args.size(), false);
    std::string key;
    bool anyMapped = false;
    for (size_t i = 0; i < args.size(); i++) {
        const Param& p = d->params[i];
        if (p.kind != ParamKind::Normal || p.kwOnly) return interpret();
        JT t = JT::None;
        Rng rg;
        if (p.type && typeFromNode(p.type, t, rg)) {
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
        e->lastTypes = types;
        e->lastMapped = mapped;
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
            as<MatrixObj>(out)->d[k] = r.num();
        }
        return out;
    }
    CallState st{&I, {}};
    AxCtxH ctx;
    initCtx(ctx, &st);
    std::vector<AxValH> av(args.size() + 1), gv(c.globals.size() + 1);
    std::vector<std::vector<double>> fbuf;
    std::vector<std::vector<int64_t>> ibuf;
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
            for (size_t k = 0; k < items.size() && k < buf.size(); k++) if (items[k].num() != buf[k]) items[k] = Value::flt(buf[k]);
        } else if (c.pt[i] == JT::ArrI) {
            auto& items = as<ListObj>(args[i])->items;
            auto& buf = ibuf[ii++];
            for (size_t k = 0; k < items.size() && k < buf.size(); k++) if (items[k].i != buf[k]) items[k] = Value::integer(buf[k]);
        }
    }
    if (rc) I.raise(errorClass(rc), ctx.msg);
    if (anyMapped) {
        if (c.ret == JT::Bool) as<MatrixObj>(mapOut)->isBool = true;
        return mapOut;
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
Value makeJit(Interp& I, const Value& fn, const std::string& kind, bool strict, bool check, bool fast, const std::string& backend = "") {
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
    e->backend = backend;
    g_entries.push_back(std::move(e));
    JitEntry* raw = g_entries.back().get();
    auto b = std::make_shared<BuiltinObj>(f->decl->name, jitInvoke);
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
        raw->lastTypes = types;
        raw->lastMapped = mapped;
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
    std::string backend;
    for (auto& kv : a.kw) {
        const std::string& k = nameOf(kv.first);
        if (k == "strict") strict = I.truthy(kv.second);
        else if (k == "check") check = I.truthy(kv.second);
        else if (k == "fast") fast = I.truthy(kv.second);
        else if (k == "backend") {
            backend = I.str(kv.second);
            if (backend == "cxx" || backend == "cpp") backend = "c++";
            if (backend != "llvm" && backend != "c++" && backend != "auto") I.raise("ValueError", "@" + kind + ": backend musi być \"llvm\", \"c++\" albo \"auto\"");
            if (backend == "auto") backend.clear();
        } else I.raise("TypeError", "@" + kind + ": nieznana opcja '" + k + "' (strict, check, fast, backend)");
    }
    auto b = std::make_shared<BuiltinObj>(kind, [](Interp& I2, Value s, Args& b2) -> Value {
        argCount(I2, b2, 1, 1, "dekorator");
        auto* t = as<TupleObj>(s);
        return makeJit(I2, b2.pos[0], as<StrObj>(t->items[0])->s, t->items[1].b, t->items[2].b, t->items[3].b, as<StrObj>(t->items[4])->s);
    });
    b->data = mkTuple({mkStr(kind), Value::boolean(strict), Value::boolean(check), Value::boolean(fast), mkStr(backend)});
    return Value::obj(b);
}

Value jitStatus(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "jit_status");
    JitEntry* e = entryOf(a.pos[0]);
    if (!e) return mkStr("interpreter: funkcja bez @jit");
    return mkStr(e->lastStatus);
}

const char* jtName(JT t) {
    switch (t) {
        case JT::Bool: return "bool";
        case JT::I64: return "int";
        case JT::F64: return "float";
        case JT::Mat: return "Matrix";
        case JT::ArrF: return "List<f64>";
        case JT::ArrI: return "List<int>";
        case JT::Void: return "none";
        default: return "?";
    }
}

// typy do jit_ir: z ostatniego wywołania albo z adnotacji parametrów
bool irTypes(Interp& I, JitEntry* e, std::vector<JT>& types, std::vector<bool>& mapped) {
    if (!e->lastTypes.empty() || e->f->decl->params.empty()) { types = e->lastTypes; mapped = e->lastMapped; if (mapped.size() != types.size()) mapped.assign(types.size(), false); return true; }
    for (auto& p : e->f->decl->params) {
        JT t = JT::None;
        Rng rg;
        if (!p.type || !typeFromNode(p.type, t, rg)) return false;
        types.push_back(t);
    }
    mapped.assign(types.size(), false);
    (void)I;
    return true;
}

// jit_ir(f): tekst LLVM IR funkcji (dla typów z ostatniego wywołania albo z adnotacji) — nie wymaga LLVM
Value jitIr(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "jit_ir");
    JitEntry* e = entryOf(a.pos[0]);
    if (!e) I.raise("TypeError", "jit_ir(): funkcja musi mieć dekorator @jit / @aot / @parallel");
    std::vector<JT> types;
    std::vector<bool> mapped;
    if (!irTypes(I, e, types, mapped)) I.raise("TypeError", "jit_ir(): wywołaj funkcję albo dodaj adnotacje typów parametrów, aby ustalić ich typy");
    try {
        TU tu(I);
        tu.check = e->check;
        Fn* root = tu.instance(e->f->decl, e->f->closure, types, e->f->decl->body);
        generate(tu);
        std::string sfx;
        return mkStr(llvmModule(tu, root, mapped, e->f->decl->name, sfx));
    } catch (NotCompilable& nc) {
        I.raise("TypeError", "jit_ir(): " + nc.why + (nc.line ? " (linia " + std::to_string(nc.line) + ")" : ""));
    }
}

// jit_info(f): stan kompilacji — backend, warianty (sygnatury typów) i powód wykonania w interpreterze
Value jitInfo(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "jit_info");
    auto d = std::make_shared<DictObj>();
    JitEntry* e = entryOf(a.pos[0]);
    if (!e) {
        d->set(mkStr("status"), mkStr("interpreter: funkcja bez @jit"));
        d->set(mkStr("backend"), mkStr("interpreter"));
        return Value::obj(d);
    }
    d->set(mkStr("status"), mkStr(e->lastStatus));
    d->set(mkStr("preference"), mkStr(backendPreference(e)));
    std::string backend = "interpreter", note;
    auto vars = mkList();
    for (auto& kv : e->variants) {
        const Compiled& c = kv.second;
        std::string sig = "(";
        for (size_t i = 0; i < c.pt.size(); i++) sig += (i ? ", " : "") + std::string(jtName(c.pt[i]));
        sig += ") -> " + std::string(jtName(c.ret));
        auto v = std::make_shared<DictObj>();
        v->set(mkStr("signature"), mkStr(c.ok ? sig : kv.first));
        v->set(mkStr("backend"), mkStr(c.ok ? c.backend : "interpreter"));
        if (!c.ok) v->set(mkStr("reason"), mkStr(c.why));
        if (!c.llvmNote.empty()) v->set(mkStr("llvm"), mkStr(c.llvmNote));
        as<ListObj>(vars)->items.push_back(Value::obj(v));
        if (c.ok) backend = c.backend;
        if (!c.llvmNote.empty()) note = c.llvmNote;
    }
    d->set(mkStr("backend"), mkStr(backend));
    if (!note.empty()) d->set(mkStr("llvm"), mkStr(note));
    d->set(mkStr("variants"), vars);
    return Value::obj(d);
}

// jit_backends(): dostępne backendy kodu natywnego na tej maszynie
Value jitBackends(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 0, "jit_backends");
    auto d = std::make_shared<DictObj>();
    LlvmApi& A = llvmApi();
    d->set(mkStr("llvm-orc"), A.ok ? mkStr(A.lib) : Value());
    if (!A.ok) d->set(mkStr("llvm-orc-reason"), mkStr(A.why));
    std::string cl = clangPath();
    d->set(mkStr("clang"), cl.empty() ? Value() : mkStr(cl));
    std::string why;
    bool cxx = cxxAvailable(&why);
    d->set(mkStr("c++"), Value::boolean(cxx));
    if (!cxx) d->set(mkStr("c++-reason"), mkStr(why));
    d->set(mkStr("preference"), mkStr(backendPreference(nullptr)));
    d->set(mkStr("threads"), Value::integer(pool::workers()));
    return Value::obj(d);
}

}   // namespace

void installJit(Interp& I, const EnvRef& builtins) {
    (void)I;
    for (const char* k : {"jit", "aot", "parallel_fn", "elementwise"}) {
        auto b = std::make_shared<BuiltinObj>(k, jitDecorator);
        b->data = mkStr(std::string(k) == "parallel_fn" ? "parallel" : k);
        builtins->define(intern(k), Value::obj(b));
    }
    builtins->define(intern("jit_status"), mkBuiltin("jit_status", jitStatus));
    builtins->define(intern("jit_info"), mkBuiltin("jit_info", jitInfo));
    builtins->define(intern("jit_ir"), mkBuiltin("jit_ir", jitIr));
    builtins->define(intern("jit_backends"), mkBuiltin("jit_backends", jitBackends));
}

} // namespace ax
