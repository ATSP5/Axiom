// Axiom — tensor<T, d1, ..., dn>: n-wymiarowe tablice na CPU i na kartach NVIDIA.
// Tensor to widok: dane (bufor na CPU albo na karcie), przesunięcie, kształt i kroki; wycinek, transpozycja i zmiana
// kształtu nie kopiują danych. Działania na CPU: porcje po 1024 elementy, duże tensory na wielu wątkach. Działania na
// karcie: małe kernele generowane tutaj, uruchamiane przez gpuRun (cuda.cpp). Tensor z karty nigdy nie liczy się na CPU.
#include "cuda.h"
#include "native.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <thread>

namespace ax {

using namespace nat;

namespace {

enum class DT : uint8_t { F32, F64, I32, I64, U8, Bool };
constexpr int kMaxDims = 8;
const char* kDtName[] = {"f32", "f64", "i32", "i64", "u8", "bool"};
const char* kDtC[] = {"float", "double", "int", "int64_t", "unsigned char", "bool"};
size_t dtSize(DT t) { return t == DT::F64 || t == DT::I64 ? 8 : t == DT::U8 || t == DT::Bool ? 1 : 4; }
bool dtFloat(DT t) { return t == DT::F32 || t == DT::F64; }
GT dtBuf(DT t) { return t == DT::Bool ? GT::BufU8 : (GT)((int)GT::BufF32 + (int)t); }
bool dtParse(const std::string& n, DT& t) {
    for (int i = 0; i < 6; i++) if (n == kDtName[i]) { t = (DT)i; return true; }
    if (n == "float") t = DT::F64;
    else if (n == "int") t = DT::I64;
    else return false;
    return true;
}

using Shape = std::vector<int64_t>;

struct TensorObj : InstanceObj {
    DT t = DT::F64;
    Shape d, s;                       // kształt i kroki (w elementach)
    int64_t off = 0;
    std::shared_ptr<std::vector<char>> host;
    Value buf;                        // buffer<T> na karcie
    int dev = -1;                     // -1: CPU
    char lazy = 0;                    // tensor.zeros() bez kształtu: kształt i typ nada deklaracja zmiennej
    using InstanceObj::InstanceObj;
    int64_t size() const { int64_t n = 1; for (int64_t x : d) n *= x; return n; }
    char* at(int64_t k) const { return host->data() + (size_t)k * dtSize(t); }
};
ClassObj* g_cls = nullptr;
Ref g_ref;

TensorObj* T(const Value& v) { return static_cast<TensorObj*>(as<InstanceObj>(v)); }

std::string shapeStr(const Shape& d) {
    std::string s = "(";
    for (size_t i = 0; i < d.size(); i++) s += (i ? ", " : "") + std::to_string(d[i]);
    return s + (d.size() == 1 ? ",)" : ")");
}
std::string devStr(int dev) { return dev < 0 ? "cpu" : "gpu:" + std::to_string(dev); }

Shape denseStrides(const Shape& d) {
    Shape s(d.size());
    int64_t k = 1;
    for (size_t i = d.size(); i-- > 0;) { s[i] = k; k *= d[i]; }
    return s;
}
bool contiguous(const TensorObj* a) {
    int64_t k = 1;
    for (size_t i = a->d.size(); i-- > 0;) { if (a->d[i] != 1 && a->s[i] != k) return false; k *= a->d[i]; }
    return true;
}
Value newTensor(Interp& I, DT t, const Shape& d, int dev, bool zero) {
    if (d.size() > kMaxDims) I.raise("ValueError", "tensor może mieć najwyżej 8 wymiarów");
    double n = 1;
    for (int64_t x : d) {
        if (x < 0) I.raise("ValueError", "wymiar tensora nie może być ujemny");
        n *= (double)x;
    }
    if (n * (double)dtSize(t) > 1e12) I.raise("ValueError", "tensor " + shapeStr(d) + " jest za duży");
    auto o = makeObj<TensorObj>(g_cls, g_ref);
    o->t = t;
    o->d = d;
    o->s = denseStrides(d);
    o->dev = dev;
    if (dev < 0) o->host = std::make_shared<std::vector<char>>((size_t)o->size() * dtSize(t));
    else o->buf = gpuBuffer(I, dev, dtBuf(t), o->size(), zero);
    return Value::obj(o);
}
Value viewOf(const TensorObj* a, Shape d, Shape s, int64_t off) {
    auto o = makeObj<TensorObj>(g_cls, g_ref);
    o->t = a->t; o->dev = a->dev; o->host = a->host; o->buf = a->buf;
    o->d = std::move(d); o->s = std::move(s); o->off = off;
    return Value::obj(o);
}

// ======================================================================= przechodzenie po elementach
// Wspólny kształt i kroki kilku operandów; sąsiednie wymiary leżące po kolei są sklejane.
constexpr int kOps = 4;
struct Dims {
    int r = 0, ops = 0;
    int64_t n = 1, d[kMaxDims] = {}, s[kOps][kMaxDims] = {}, base[kOps] = {};
};
Dims makeDims(const Shape& d, const std::vector<std::pair<const Shape*, int64_t>>& ops) {
    Dims D;
    D.ops = (int)ops.size();
    for (int k = 0; k < D.ops; k++) D.base[k] = ops[(size_t)k].second;
    for (int64_t x : d) D.n *= x;
    for (size_t i = 0; i < d.size(); i++) {
        if (d[i] == 1) continue;
        bool join = D.r > 0;
        for (int k = 0; k < D.ops && join; k++) join = D.s[k][D.r - 1] == (*ops[(size_t)k].first)[i] * d[i];
        const int at = join ? D.r - 1 : D.r++;
        D.d[at] = join ? D.d[at] * d[i] : d[i];
        for (int k = 0; k < D.ops; k++) D.s[k][at] = (*ops[(size_t)k].first)[i];
    }
    if (D.r == 0) { D.r = 1; D.d[0] = 1; }
    return D;
}
constexpr int64_t kChunk = 1024;
template <class F> void walk(const Dims& D, int64_t k0, int64_t k1, F&& f) {
    int64_t idx[kMaxDims], off[kOps];
    for (int k = 0; k < D.ops; k++) off[k] = D.base[k];
    int64_t rest = k0;
    for (int i = D.r - 1; i >= 0; i--) {
        idx[i] = D.d[i] ? rest % D.d[i] : 0;
        rest = D.d[i] ? rest / D.d[i] : 0;
        for (int k = 0; k < D.ops; k++) off[k] += idx[i] * D.s[k][i];
    }
    const int last = D.r - 1;
    while (k0 < k1) {
        const int64_t len = std::min({D.d[last] - idx[last], k1 - k0, kChunk});
        f(off, len);
        k0 += len;
        idx[last] += len;
        for (int k = 0; k < D.ops; k++) off[k] += len * D.s[k][last];
        for (int i = last; i > 0 && idx[i] == D.d[i]; i--) {
            idx[i] = 0;
            idx[i - 1]++;
            for (int k = 0; k < D.ops; k++) off[k] += D.s[k][i - 1] - D.d[i] * D.s[k][i];
        }
    }
}
// f(k0, k1) na wielu wątkach; work: przybliżona liczba prostych działań
template <class F> void parallel(int64_t n, double work, int64_t align, F&& f) {
    static const int hw = (int)std::max(1u, std::thread::hardware_concurrency());
    const int t = (int)std::min<double>({(double)hw, work / 250000, (double)((n + align - 1) / align)});
    if (t <= 1) { f((int64_t)0, n); return; }
    const int64_t step = ((n + t - 1) / t + align - 1) / align * align;
    std::vector<std::thread> th;
    for (int64_t k = step; k < n; k += step) th.emplace_back([&f, k, e = std::min(n, k + step)] { f(k, e); });
    f((int64_t)0, std::min(n, step));
    for (auto& x : th) x.join();
}

// ======================================================================= działania
enum Op {
    Add, Sub, Mul, Div, FloorDiv, Mod, Pow, Min, Max, And, Or, Xor, Shl, Shr, Eq, Ne, Lt, Le, Gt, Ge,
    Cast, Neg, Inv, Abs, Sign, Floor, Ceil, Round, Sqrt, Exp, Log, Log2, Log10, Sin, Cos, Tan, Asin, Acos, Atan, Sinh, Cosh, Tanh,
    Where
};
// name; wyrażenie na karcie dla liczb zmiennoprzecinkowych i całkowitych (x, y, z: operandy typu obliczeń C)
struct OpInfo { const char *name, *f, *i; };
const OpInfo kOp[] = {
    {"+", "x + y", "x + y"}, {"-", "x - y", "x - y"}, {"*", "x * y", "x * y"}, {"/", "x / y", nullptr},
    {"//", "axm::floor(x / y)", "ax_floordiv(x, y)"}, {"%", "axt_mod(x, y)", "ax_mod(x, y)"}, {"^", "axm::pow(x, y)", "ax_ipow(x, y)"},
    {"minimum", "(x < y || x != x) ? x : y", "x < y ? x : y"}, {"maximum", "(x > y || x != x) ? x : y", "x > y ? x : y"},
    {"&", nullptr, "x & y"}, {"|", nullptr, "x | y"}, {"xor", nullptr, "x ^ y"}, {"<<", nullptr, "ax_shl(x, y)"}, {">>", nullptr, "ax_shr(x, y)"},
    {"==", "x == y", "x == y"}, {"!=", "x != y", "x != y"}, {"<", "x < y", "x < y"}, {"<=", "x <= y", "x <= y"}, {">", "x > y", "x > y"}, {">=", "x >= y", "x >= y"},
    {"astype", "x", "x"}, {"-", "-x", "-x"}, {"~", nullptr, "~x"}, {"abs", "axm::fabs(x)", "x < 0 ? -x : x"},
    {"sign", "x > 0 ? (C)1 : x < 0 ? (C)-1 : x", "(int64_t)(x > 0) - (int64_t)(x < 0)"},
    {"floor", "axm::floor(x)", "x"}, {"ceil", "axm::ceil(x)", "x"}, {"round", "axt_rint(x)", "x"},
    {"sqrt", "axm::sqrt(x)", nullptr}, {"exp", "axm::exp(x)", nullptr}, {"log", "axm::log(x)", nullptr}, {"log2", "axm::log2(x)", nullptr}, {"log10", "axm::log10(x)", nullptr},
    {"sin", "axm::sin(x)", nullptr}, {"cos", "axm::cos(x)", nullptr}, {"tan", "axm::tan(x)", nullptr},
    {"asin", "axm::asin(x)", nullptr}, {"acos", "axm::acos(x)", nullptr}, {"atan", "axm::atan(x)", nullptr},
    {"sinh", "axm::sinh(x)", nullptr}, {"cosh", "axm::cosh(x)", nullptr}, {"tanh", "axm::tanh(x)", nullptr},
    {"where", "x != 0 ? y : z", "x != 0 ? y : z"},
};
bool isCompare(int op) { return op >= Eq && op <= Ge; }

enum Err { OK, DivZero, Range, NegExp, NegShift, BadInt };
struct ErrFlag {
    std::atomic<int> e{OK};
    void set(int x) { if (x) { int z = OK; e.compare_exchange_strong(z, x); } }
    void raise(Interp& I, const std::string& name, DT out) {
        switch (e.load()) {
            case OK: return;
            case DivZero: I.raise("ZeroDivisionError", "tensor " + name + ": dzielenie całkowite przez zero");
            case Range: I.raise("OverflowError", "tensor " + name + ": wynik poza zakresem typu " + kDtName[(int)out]);
            case NegExp: I.raise("ValueError", "tensor ^: ujemny wykładnik całkowity (użyj wykładnika float)");
            case NegShift: I.raise("ValueError", "tensor " + name + ": ujemne przesunięcie");
            default: I.raise("OverflowError", "tensor " + name + ": wartości nie można zamienić na " + kDtName[(int)out]);
        }
    }
};

template <class C, class S> void loadAs(const char* base, int64_t off, int64_t st, int64_t n, C* o) {
    const S* p = reinterpret_cast<const S*>(base) + off;
    if (st == 1) for (int64_t i = 0; i < n; i++) o[i] = (C)p[i];
    else for (int64_t i = 0; i < n; i++) o[i] = (C)p[i * st];
}
template <class C> void loadRow(DT t, const char* base, int64_t off, int64_t st, int64_t n, C* o) {
    switch (t) {
        case DT::F32: loadAs<C, float>(base, off, st, n, o); break;
        case DT::F64: loadAs<C, double>(base, off, st, n, o); break;
        case DT::I32: loadAs<C, int32_t>(base, off, st, n, o); break;
        case DT::I64: loadAs<C, int64_t>(base, off, st, n, o); break;
        default: loadAs<C, uint8_t>(base, off, st, n, o); break;
    }
}
template <class S, class C> int storeAs(char* base, int64_t off, int64_t st, int64_t n, const C* r) {
    S* p = reinterpret_cast<S*>(base) + off;
    bool bad = false;
    for (int64_t i = 0; i < n; i++) {
        const C x = r[i];
        if constexpr (std::is_floating_point_v<S>) p[i * st] = (S)x;
        else if constexpr (std::is_floating_point_v<C>) {      // float -> int: część całkowita, z kontrolą zakresu
            const double lo = (double)std::numeric_limits<S>::min(), hi = (double)std::numeric_limits<S>::max();
            const double y = std::trunc((double)x);
            const bool ok = y >= lo && (sizeof(S) == 8 ? y < 9223372036854775808.0 : y <= hi);
            bad |= !ok;
            p[i * st] = ok ? (S)y : S(0);
        } else {
            if constexpr (sizeof(S) < 8) bad |= x < (C)std::numeric_limits<S>::min() || x > (C)std::numeric_limits<S>::max();
            p[i * st] = (S)x;
        }
    }
    return bad ? std::is_floating_point_v<C> ? BadInt : Range : OK;
}
template <class C> int storeRow(DT t, char* base, int64_t off, int64_t st, int64_t n, const C* r) {
    switch (t) {
        case DT::F32: return storeAs<float>(base, off, st, n, r);
        case DT::F64: return storeAs<double>(base, off, st, n, r);
        case DT::I32: return storeAs<int32_t>(base, off, st, n, r);
        case DT::I64: return storeAs<int64_t>(base, off, st, n, r);
        case DT::U8: return storeAs<uint8_t>(base, off, st, n, r);
        default: { uint8_t* p = reinterpret_cast<uint8_t*>(base) + off; for (int64_t i = 0; i < n; i++) p[i * st] = r[i] != 0; return OK; }
    }
}

template <class C> C pmod(C a, C b) {
    if constexpr (std::is_floating_point_v<C>) { C m = std::fmod(a, b); return m != 0 && ((m < 0) != (b < 0)) ? m + b : m; }
    else { const C m = b == -1 ? 0 : a % b; return m != 0 && ((m < 0) != (b < 0)) ? m + b : m; }
}
template <class C> int apply(int op, const C* x, const C* y, const C* z, C* r, int64_t n) {
#define AX_LOOP(e) for (int64_t i = 0; i < n; i++) r[i] = (C)(e); return OK
    constexpr bool F = std::is_floating_point_v<C>;
    using U = std::conditional_t<F, C, uint64_t>;             // i64 przepełnia się modulo 2^64, tak jak w @jit i kernelach
    switch (op) {
        case Add: AX_LOOP((U)x[i] + (U)y[i]);
        case Sub: AX_LOOP((U)x[i] - (U)y[i]);
        case Mul: AX_LOOP((U)x[i] * (U)y[i]);
        case Min: AX_LOOP((x[i] < y[i] || x[i] != x[i]) ? x[i] : y[i]);
        case Max: AX_LOOP((x[i] > y[i] || x[i] != x[i]) ? x[i] : y[i]);
        case Eq: AX_LOOP(x[i] == y[i]);
        case Ne: AX_LOOP(x[i] != y[i]);
        case Lt: AX_LOOP(x[i] < y[i]);
        case Le: AX_LOOP(x[i] <= y[i]);
        case Gt: AX_LOOP(x[i] > y[i]);
        case Ge: AX_LOOP(x[i] >= y[i]);
        case Cast: AX_LOOP(x[i]);
        case Neg: AX_LOOP((U)0 - (U)x[i]);
        case Sign: AX_LOOP(x[i] > 0 ? (C)1 : x[i] < 0 ? (C)-1 : x[i]);
        case Where: AX_LOOP(x[i] != 0 ? y[i] : z[i]);
        default: break;
    }
    if constexpr (F) {
        switch (op) {
            case Div: AX_LOOP(x[i] / y[i]);
            case FloorDiv: AX_LOOP(std::floor(x[i] / y[i]));
            case Mod: AX_LOOP(pmod(x[i], y[i]));
            case Pow: AX_LOOP(y[i] == 2 ? x[i] * x[i] : std::pow(x[i], y[i]));
            case Abs: AX_LOOP(std::fabs(x[i]));
            case Floor: AX_LOOP(std::floor(x[i]));
            case Ceil: AX_LOOP(std::ceil(x[i]));
            case Round: AX_LOOP(std::nearbyint(x[i]));
            case Sqrt: AX_LOOP(std::sqrt(x[i]));
            case Exp: AX_LOOP(std::exp(x[i]));
            case Log: AX_LOOP(std::log(x[i]));
            case Log2: AX_LOOP(std::log2(x[i]));
            case Log10: AX_LOOP(std::log10(x[i]));
            case Sin: AX_LOOP(std::sin(x[i]));
            case Cos: AX_LOOP(std::cos(x[i]));
            case Tan: AX_LOOP(std::tan(x[i]));
            case Asin: AX_LOOP(std::asin(x[i]));
            case Acos: AX_LOOP(std::acos(x[i]));
            case Atan: AX_LOOP(std::atan(x[i]));
            case Sinh: AX_LOOP(std::sinh(x[i]));
            case Cosh: AX_LOOP(std::cosh(x[i]));
            case Tanh: AX_LOOP(std::tanh(x[i]));
            default: return OK;
        }
    } else {
        int e = OK;
        switch (op) {
            case FloorDiv:
                for (int64_t i = 0; i < n; i++) {
                    if (y[i] == 0) { e = DivZero; r[i] = 0; continue; }
                    r[i] = y[i] == -1 ? (C)(0 - (uint64_t)x[i]) : (x[i] - pmod(x[i], y[i])) / y[i];
                }
                return e;
            case Mod: for (int64_t i = 0; i < n; i++) { if (y[i] == 0) { e = DivZero; r[i] = 0; } else r[i] = pmod(x[i], y[i]); } return e;
            case Pow:
                for (int64_t i = 0; i < n; i++) {
                    if (y[i] < 0) { e = NegExp; r[i] = 0; continue; }
                    uint64_t v = 1, b = (uint64_t)x[i];
                    for (uint64_t k = (uint64_t)y[i]; k; k >>= 1, b *= b) if (k & 1) v *= b;
                    r[i] = (C)v;
                }
                return e;
            case And: AX_LOOP(x[i] & y[i]);
            case Or: AX_LOOP(x[i] | y[i]);
            case Xor: AX_LOOP(x[i] ^ y[i]);
            case Shl: for (int64_t i = 0; i < n; i++) { if (y[i] < 0) e = NegShift; r[i] = y[i] < 0 || y[i] > 63 ? 0 : (C)((uint64_t)x[i] << y[i]); } return e;
            case Shr: for (int64_t i = 0; i < n; i++) { if (y[i] < 0) e = NegShift; r[i] = y[i] < 0 ? 0 : y[i] > 63 ? (x[i] < 0 ? -1 : 0) : x[i] >> y[i]; } return e;
            case Inv: AX_LOOP(~x[i]);
            case Abs: AX_LOOP(x[i] < 0 ? 0 - (uint64_t)x[i] : (uint64_t)x[i]);
            default: AX_LOOP(x[i]);                            // floor, ceil, round liczb całkowitych
        }
    }
#undef AX_LOOP
}

// operand: tensor albo liczba
struct Arg {
    const TensorObj* t = nullptr;
    Value v;                          // utrzymuje tensor przy życiu albo wartość liczby
    Shape s;                          // kroki po rozszerzeniu do wspólnego kształtu
    bool isFloat() const { return t ? dtFloat(t->t) : v.isFloat(); }
};

template <class C> void runCpu(Interp& I, int op, const Dims& D, TensorObj* out, const std::vector<Arg>& in) {
    ErrFlag err;
    const double cost = op >= Sqrt && op < Where ? 12 : op == Pow || op == Mod || op == FloorDiv ? 8 : 1;
    parallel(D.n, (double)D.n * cost, kChunk, [&](int64_t k0, int64_t k1) {
        std::vector<C> tmp((size_t)kChunk * 4);
        C* tb[3] = {tmp.data(), tmp.data() + kChunk, tmp.data() + 2 * kChunk};
        for (size_t j = 0; j < in.size(); j++) if (!in[j].t) std::fill_n(tb[j], kChunk, in[j].v.isFloat() ? (C)in[j].v.f : (C)(in[j].v.isInt() ? in[j].v.i : (int64_t)in[j].v.b));
        const DT native = std::is_same_v<C, float> ? DT::F32 : std::is_same_v<C, double> ? DT::F64 : DT::I64;
        walk(D, k0, k1, [&](const int64_t* off, int64_t n) {
            const C* p[3] = {tb[0], tb[1], tb[2]};
            for (size_t j = 0; j < in.size(); j++) {
                if (!in[j].t) continue;
                const int64_t st = n > 1 ? D.s[j + 1][D.r - 1] : 1;
                if (in[j].t->t == native && st == 1) p[j] = reinterpret_cast<const C*>(in[j].t->host->data()) + off[j + 1];
                else loadRow(in[j].t->t, in[j].t->host->data(), off[j + 1], st, n, tb[j]);
            }
            const int64_t so = n > 1 ? D.s[0][D.r - 1] : 1;
            const bool direct = out->t == native && so == 1;
            C* r = direct ? reinterpret_cast<C*>(out->host->data()) + off[0] : tmp.data() + 3 * kChunk;
            err.set(apply<C>(op, p[0], p[1], p[2], r, n));
            if (!direct) err.set(storeRow(out->t, out->host->data(), off[0], so, n, r));
        });
    });
    err.raise(I, kOp[op].name, out->t);
}

// ---- kernele działań
const char* kGpuHelp = R"AXP(
static __forceinline__ __device__ float axt_rint(float x) { return ::rintf(x); }
static __forceinline__ __device__ double axt_rint(double x) { return ::rint(x); }
template <class T> static __forceinline__ __device__ T axt_mod(T a, T b) { T m = axm::fmod(a, b); if (m != 0 && ((m < 0) != (b < 0))) m += b; return m; }
template <class T> struct AxPut;
template <> struct AxPut<float> { template <class C> static __forceinline__ __device__ float to(C x) { return (float)x; } };
template <> struct AxPut<double> { template <class C> static __forceinline__ __device__ double to(C x) { return (double)x; } };
template <> struct AxPut<bool> { template <class C> static __forceinline__ __device__ bool to(C x) { return x != 0; } };
static __forceinline__ __device__ int64_t axt_int(int64_t x) { return x; }
static __forceinline__ __device__ int64_t axt_int(bool x) { return x; }
static __forceinline__ __device__ int64_t axt_int(float x) { return ax_f2i(::truncf(x)); }
static __forceinline__ __device__ int64_t axt_int(double x) { return ax_f2i(::trunc(x)); }
template <> struct AxPut<int64_t> { template <class C> static __forceinline__ __device__ int64_t to(C x) { return axt_int(x); } };
template <> struct AxPut<int> { template <class C> static __forceinline__ __device__ int to(C x) { return (int)ax_rng(axt_int(x), -2147483648LL, 2147483647LL, "i32"); } };
template <> struct AxPut<unsigned char> { template <class C> static __forceinline__ __device__ unsigned char to(C x) { return (unsigned char)ax_rng(axt_int(x), 0, 255, "u8"); } };
static __forceinline__ __device__ uint64_t axt_mix(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL; z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL; return z ^ (z >> 31);
}
)AXP";

using Uses = std::vector<std::pair<Value, bool>>;
union Slot { int64_t i; double f; unsigned long long p; };

unsigned long long gpuAddr(Interp& I, const TensorObj* a) {
    GT t; int64_t n; unsigned long long p;
    gpuBufferInfo(I, a->buf, t, n, p);
    return p + (unsigned long long)(a->off * (int64_t)dtSize(a->t));
}
const char* ctName(int ct) { return ct == 0 ? "float" : ct == 1 ? "double" : "int64_t"; }

// ct: typ obliczeń (0: f32, 1: f64, 2: i64)
void runGpu(Interp& I, int op, int ct, const Dims& D, TensorObj* out, const std::vector<Arg>& in) {
    const std::string C = ctName(ct), R = std::to_string(D.r), K = std::to_string(D.ops);
    std::string key = "el:" + std::to_string(op) + ":" + std::to_string(ct) + ":" + R + ":" + std::to_string((int)out->t);
    for (auto& a : in) key += a.t ? "," + std::to_string((int)a.t->t) : std::string(",v");
    auto src = [&] {
        std::string s = kGpuHelp;
        s += "struct AxS { int64_t n, d[" + R + "], s[" + K + "][" + R + "]; };\ntypedef " + C + " C;\n";
        s += "extern \"C\" __global__ void axk(AxS S, " + std::string(kDtC[(int)out->t]) + "* o";
        for (size_t j = 0; j < in.size(); j++) s += std::string(", ") + (in[j].t ? std::string("const ") + kDtC[(int)in[j].t->t] + "*" : "AxVal") + " a" + std::to_string(j);
        s += ") {\n    int64_t i = (int64_t)blockIdx.x * blockDim.x + threadIdx.x;\n    if (i >= S.n) return;\n    int64_t p[" + K + "] = {};\n";
        s += "    for (int r = " + R + " - 1; r >= 0; r--) { const int64_t q = r ? i % S.d[r] : i; if (r) i /= S.d[r]; for (int k = 0; k < " + K + "; k++) p[k] += q * S.s[k][r]; }\n";
        const char* nm[] = {"x", "y", "z"};
        for (size_t j = 0; j < in.size(); j++) {
            s += std::string("    const C ") + nm[j] + " = (C)a" + std::to_string(j);
            s += in[j].t ? "[p[" + std::to_string(j + 1) + "]];\n" : ct == 2 ? ".i;\n" : ".f;\n";
        }
        s += "    o[p[0]] = AxPut<" + std::string(kDtC[(int)out->t]) + ">::to(" + (ct == 2 ? kOp[op].i : kOp[op].f) + ");\n}\n";
        return s;
    };
    std::vector<int64_t> S{D.n};
    S.insert(S.end(), D.d, D.d + D.r);
    for (int k = 0; k < D.ops; k++) S.insert(S.end(), D.s[k], D.s[k] + D.r);
    Slot sl[kOps];
    std::vector<void*> args{S.data(), &sl[0]};
    sl[0].p = gpuAddr(I, out);
    Uses uses{{out->buf, true}};
    for (size_t j = 0; j < in.size(); j++) {
        if (in[j].t) { sl[j + 1].p = gpuAddr(I, in[j].t); uses.emplace_back(in[j].t->buf, false); }
        else if (ct == 2) sl[j + 1].i = in[j].v.isInt() ? in[j].v.i : in[j].v.b;
        else sl[j + 1].f = in[j].v.isBool() ? (double)in[j].v.b : in[j].v.num();
        args.push_back(&sl[j + 1]);
    }
    gpuRun(I, out->dev, std::string("tensor ") + kOp[op].name, key, src, (D.n + 255) / 256, 256, args, uses);
}

// ---- wspólny kształt, urządzenie, typy
Shape broadcast(Interp& I, const std::vector<const Shape*>& all, const std::string& what) {
    Shape d;
    for (auto* s : all) {
        if (s->size() > d.size()) d.insert(d.begin(), s->size() - d.size(), 1);
        for (size_t k = 0; k < s->size(); k++) {
            int64_t& x = d[d.size() - 1 - k];
            const int64_t y = (*s)[s->size() - 1 - k];
            if (x == y || y == 1) continue;
            if (x != 1) {
                std::string m;
                for (auto* q : all) m += (m.empty() ? "" : " i ") + shapeStr(*q);
                I.raise("ValueError", "tensor " + what + ": niezgodne kształty " + m);
            }
            x = y;
        }
    }
    return d;
}
Shape expandStrides(const TensorObj* a, const Shape& d) {
    Shape s(d.size(), 0);
    const size_t skip = d.size() - a->d.size();
    for (size_t i = 0; i < a->d.size(); i++) s[skip + i] = a->d[i] == 1 && d[skip + i] != 1 ? 0 : a->s[i];
    return s;
}
int sameDevice(Interp& I, const std::vector<Arg>& in, const std::string& what) {
    const TensorObj* first = nullptr;
    for (auto& a : in) {
        if (!a.t) continue;
        if (!first) first = a.t;
        else if (a.t->dev != first->dev)
            I.raise("ValueError", "tensor " + what + ": operandy są na różnych urządzeniach (" + devStr(first->dev) + " i " + devStr(a.t->dev) + ") — przenieś jeden z nich: .to(...)");
    }
    return first ? first->dev : -1;
}
Arg argOf(Interp& I, const Value& v, const std::string& what) {
    Arg a;
    a.v = v;
    if (isTensor(v)) a.t = T(v);
    else if (!v.isNum() && !v.isBool()) I.raise("TypeError", "tensor " + what + ": oczekiwano tensora albo liczby, nie '" + I.typeName(v) + "'");
    return a;
}
bool fits(DT t, int64_t x) { return t == DT::I32 ? x >= INT32_MIN && x <= INT32_MAX : t == DT::U8 ? x >= 0 && x <= 255 : t == DT::I64; }
// Wspólny typ: f64 > f32 > i64 > i32 > u8 > bool; liczba (nie tensor) nie zmienia typu tensora, jeśli się w nim mieści.
DT promote(const std::vector<Arg>& in, size_t from = 0) {
    static const int rank[] = {4, 5, 2, 3, 1, 0};
    static const DT back[] = {DT::Bool, DT::U8, DT::I32, DT::I64, DT::F32, DT::F64};
    int r = -1;
    for (size_t i = from; i < in.size(); i++) if (in[i].t) r = std::max(r, rank[(int)in[i].t->t]);
    for (size_t i = from; i < in.size(); i++) {
        if (in[i].t) continue;
        const Value& v = in[i].v;
        if (v.isFloat()) r = r >= 4 ? r : 5;
        else if (v.isInt()) { if (r < 1 || (r < 4 && !fits(back[r], v.i))) r = 3; }
        else r = std::max(r, 0);
    }
    return back[r];
}

// Wykonuje działanie i zapisuje wynik do out (tensor albo widok o kształcie d).
void execInto(Interp& I, int op, int ct, TensorObj* out, std::vector<Arg>& in) {
    std::vector<std::pair<const Shape*, int64_t>> ops{{&out->s, out->dev < 0 ? out->off : 0}};
    for (auto& a : in) if (a.t) a.s = expandStrides(a.t, out->d); else a.s.assign(out->d.size(), 0);
    for (auto& a : in) ops.emplace_back(&a.s, a.t && out->dev < 0 ? a.t->off : 0);
    const Dims D = makeDims(out->d, ops);
    if (D.n == 0) return;
    if (out->dev >= 0) runGpu(I, op, ct, D, out, in);
    else if (ct == 0) runCpu<float>(I, op, D, out, in);
    else if (ct == 1) runCpu<double>(I, op, D, out, in);
    else runCpu<int64_t>(I, op, D, out, in);
}
int ctOf(DT t) { return t == DT::F32 ? 0 : t == DT::F64 ? 1 : 2; }
Value exec(Interp& I, int op, int ct, DT out, std::vector<Arg> in) {
    std::vector<const Shape*> shapes;
    for (auto& a : in) if (a.t) shapes.push_back(&a.t->d);
    const int dev = sameDevice(I, in, kOp[op].name);
    Value r = newTensor(I, out, broadcast(I, shapes, kOp[op].name), dev, false);
    execInto(I, op, ct, T(r), in);
    return r;
}
// zapis do widoku: out[...] = src
void assign(Interp& I, TensorObj* out, const Value& v) {
    std::vector<Arg> in{argOf(I, v, "=")};
    Value keep;
    if (in[0].t) {
        if (in[0].t->dev != out->dev) I.raise("ValueError", "tensor =: tensory są na różnych urządzeniach (" + devStr(out->dev) + " i " + devStr(in[0].t->dev) + ") — przenieś jeden z nich: .to(...)");
        Shape d = broadcast(I, {&out->d, &in[0].t->d}, "=");
        if (d != out->d) I.raise("ValueError", "tensor =: kształt " + shapeStr(in[0].t->d) + " nie pasuje do " + shapeStr(out->d));
        if (!dtFloat(out->t) && dtFloat(in[0].t->t)) I.raise("TypeError", std::string("tensor =: zapis ") + kDtName[(int)in[0].t->t] + " do tensora " + kDtName[(int)out->t] + " wymaga jawnej zamiany: .astype(\"" + kDtName[(int)out->t] + "\")");
        const bool same = out->dev < 0 ? in[0].t->host == out->host : in[0].t->buf.o == out->buf.o;
        if (same && !(in[0].t->off == out->off && in[0].t->s == out->s)) {      // nakładające się widoki
            keep = exec(I, Cast, ctOf(in[0].t->t), in[0].t->t, in);
            in[0] = argOf(I, keep, "=");
        }
    } else if (!dtFloat(out->t) && v.isFloat()) I.raise("TypeError", std::string("tensor =: liczba float w tensorze ") + kDtName[(int)out->t]);
    const DT w = in[0].t ? in[0].t->t : v.isFloat() ? DT::F64 : DT::I64;
    execInto(I, Cast, out->t == DT::F64 && w == DT::F32 ? 1 : ctOf(w), out, in);
}

Value unary(Interp& I, int op, const Value& a) {
    DT t = T(a)->t;
    if (op >= Sqrt && !dtFloat(t)) t = DT::F64;
    if (op == Inv) {
        if (dtFloat(t)) I.raise("TypeError", "tensor ~: operator działa na liczbach całkowitych i bool");
        if (t == DT::Bool) return exec(I, Eq, 2, DT::Bool, {argOf(I, a, "~"), argOf(I, Value::integer(0), "~")});
    } else if (t == DT::Bool && op != Cast) t = DT::I64;
    return exec(I, op, ctOf(t), t, {argOf(I, a, kOp[op].name)});
}
Value castTo(Interp& I, const Value& a, DT t) {
    const DT s = T(a)->t;
    return exec(I, Cast, s == DT::F32 && t == DT::F64 ? 1 : ctOf(s), t, {argOf(I, a, "astype")});
}
Value binary(Interp& I, int op, const Value& a, const Value& b) {
    const std::string nm = kOp[op].name;
    std::vector<Arg> in{argOf(I, a, nm), argOf(I, b, nm)};
    DT t = promote(in);
    if (isCompare(op)) {
        // liczba float porównywana z tensorem całkowitym: obliczenia f64
        return exec(I, op, ctOf(t), DT::Bool, in);
    }
    if (op == And || op == Or || op == Xor || op == Shl || op == Shr) {
        if (dtFloat(t)) I.raise("TypeError", "tensor " + nm + ": operator bitowy działa na liczbach całkowitych i bool");
        if (t == DT::Bool && op >= Shl) t = DT::I64;
    } else if (t == DT::Bool && op != Min && op != Max) t = DT::I64;
    if (op == Div && !dtFloat(t)) t = DT::F64;
    if (op == Pow && !dtFloat(t) && !in[1].t && in[1].v.isInt() && in[1].v.i < 0) t = DT::F64;
    return exec(I, op, ctOf(t), t, in);
}
Value where(Interp& I, const Value& c, const Value& a, const Value& b) {
    std::vector<Arg> in{argOf(I, c, "where"), argOf(I, a, "where"), argOf(I, b, "where")};
    if (!in[0].t && !in[1].t && !in[2].t) I.raise("TypeError", "tensor.where(warunek, a, b): co najmniej jeden argument musi być tensorem");
    DT t = in[1].t || in[2].t ? promote(in, 1) : a.isFloat() || b.isFloat() ? DT::F64 : a.isInt() || b.isInt() ? DT::I64 : DT::Bool;
    // warunek f64 / i64 mógłby stracić wartość w f32: najpierw na bool
    Value mask;
    if (in[0].t && in[0].t->t != DT::Bool) { mask = binary(I, Ne, c, Value::integer(0)); in[0] = argOf(I, mask, "where"); }
    return exec(I, Where, ctOf(t), t, in);
}
Value contig(Interp& I, const Value& a) { return contiguous(T(a)) ? a : exec(I, Cast, ctOf(T(a)->t), T(a)->t, {argOf(I, a, "copy")}); }

// ======================================================================= redukcje
enum Red { RSum, RProd, RMin, RMax, RArgMin, RArgMax };
const char* kRed[] = {"sum", "prod", "min", "max", "argmin", "argmax"};

template <class A> struct Acc { A v; int64_t i; };             // i < 0: jeszcze nic
template <class A> void merge(int op, Acc<A>& a, const Acc<A>& b) {
    if (b.i < 0) return;
    if (a.i < 0) { a = b; return; }
    switch (op) {
        case RSum: a.v = std::is_floating_point_v<A> ? a.v + b.v : (A)((uint64_t)a.v + (uint64_t)b.v); return;
        case RProd: a.v = std::is_floating_point_v<A> ? a.v * b.v : (A)((uint64_t)a.v * (uint64_t)b.v); return;
        default: {
            if (a.v != a.v) return;                            // nan przechodzi do wyniku
            const bool mn = op == RMin || op == RArgMin;
            if (b.v != b.v || (mn ? b.v < a.v : b.v > a.v) || (b.v == a.v && b.i < a.i)) a = b;
        }
    }
}
template <class A> void reduceCpu(int op, const TensorObj* a, const Shape& od, const Shape& os, const Shape& rd, const Shape& rs, TensorObj* out) {
    Shape none(od.size(), 0);
    const Dims O = makeDims(od, {{&os, a->off}});
    const Dims R = makeDims(rd, {{&rs, 0}});
    const int64_t kBlock = 65536, B = std::max<int64_t>(1, (R.n + kBlock - 1) / kBlock);
    std::vector<Acc<A>> acc((size_t)(O.n * B), Acc<A>{A(0), -1});
    parallel(O.n * B, (double)O.n * (double)R.n, 1, [&](int64_t t0, int64_t t1) {
        std::vector<A> tmp((size_t)kChunk);
        for (int64_t t = t0; t < t1; t++) {
            Dims D = R;
            walk(O, t / B, t / B + 1, [&](const int64_t* off, int64_t) { D.base[0] = off[0]; });
            Acc<A> r{A(0), -1};
            int64_t pos = (t % B) * kBlock;
            walk(D, pos, std::min(R.n, pos + kBlock), [&](const int64_t* off, int64_t n) {
                loadRow(a->t, a->host->data(), off[0], n > 1 ? D.s[0][D.r - 1] : 1, n, tmp.data());
                Acc<A> c{tmp[0], pos};
                if (op == RSum) { A s = 0; for (int64_t i = 0; i < n; i++) s = std::is_floating_point_v<A> ? s + tmp[(size_t)i] : (A)((uint64_t)s + (uint64_t)tmp[(size_t)i]); c.v = s; }
                else for (int64_t i = 1; i < n; i++) merge(op, c, Acc<A>{tmp[(size_t)i], pos + i});
                merge(op, r, c);
                pos += n;
            });
            acc[(size_t)t] = r;
        }
    });
    for (int64_t m = 0; m < O.n; m++) {
        Acc<A> r{A(0), -1};
        for (int64_t b = 0; b < B; b++) merge(op, r, acc[(size_t)(m * B + b)]);
        if (r.i < 0) r.v = op == RProd ? A(1) : A(0);
        if (op >= RArgMin) storeRow<int64_t>(out->t, out->host->data(), m, 1, 1, &r.i);
        else storeRow<A>(out->t, out->host->data(), m, 1, 1, &r.v);
    }
}
void reduceGpu(Interp& I, int op, int ct, const TensorObj* a, const Shape& od, const Shape& os, const Shape& rd, const Shape& rs, TensorObj* out) {
    const Dims O = makeDims(od, {{&os, 0}}), R = makeDims(rd, {{&rs, 0}});
    const std::string A = ctName(ct), No = std::to_string(O.r), Nr = std::to_string(R.r), to = kDtC[(int)out->t], ti = kDtC[(int)a->t];
    std::string common = std::string(kGpuHelp) + "struct Acc { " + A + " v; int64_t i; };\nstatic __forceinline__ __device__ void merge(Acc& a, const Acc& b) {\n    if (b.i < 0) return;\n    if (a.i < 0) { a = b; return; }\n";
    if (op == RSum) common += "    a.v += b.v;\n";
    else if (op == RProd) common += "    a.v *= b.v;\n";
    else common += std::string("    if (a.v != a.v) return;\n    if (b.v != b.v || b.v ") + (op == RMin || op == RArgMin ? "<" : ">") + " a.v || (b.v == a.v && b.i < a.i)) a = b;\n";
    common += "}\n";
    const std::string fin = std::string("AxPut<") + to + ">::to(" + (op >= RArgMin ? "r.i" : op == RProd ? "r.i < 0 ? (" + A + ")1 : r.v" : "r.v") + ")";
    const std::string init = "Acc r; r.v = 0; r.i = -1;\n";
    std::string dims = "struct AxS { int64_t M, R, G, od[" + No + "], os[" + No + "], rd[" + Nr + "], rs[" + Nr + "]; };\n";
    dims += "template <int N> static __forceinline__ __device__ int64_t at(int64_t i, const int64_t* d, const int64_t* s) { int64_t p = 0; for (int r = N - 1; r > 0; r--) { p += i % d[r] * s[r]; i /= d[r]; } return p + i * s[0]; }\n";
    const std::string id = std::to_string(op) + ":" + std::to_string(ct) + ":" + std::to_string((int)a->t) + ":" + std::to_string((int)out->t) + ":" + No + ":" + Nr;
    const std::string nm = std::string("tensor ") + kRed[op];
    // mało elementów na wynik albo dużo wyników: jeden wątek na wynik; inaczej G bloków na wynik i drugi kernel, który je łączy
    const bool single = R.n <= 256 || O.n >= 16384;
    const int64_t G = single ? 1 : std::clamp<int64_t>(R.n / (256 * 16), 1, 1024);
    std::vector<int64_t> S{O.n, R.n, G};
    S.insert(S.end(), O.d, O.d + O.r); S.insert(S.end(), O.s[0], O.s[0] + O.r);
    S.insert(S.end(), R.d, R.d + R.r); S.insert(S.end(), R.s[0], R.s[0] + R.r);
    Slot in, res, mid;
    in.p = gpuAddr(I, a);
    res.p = gpuAddr(I, out);
    if (single) {
        gpuRun(I, a->dev, nm, "r1:" + id, [&] {
            return common + dims + "extern \"C\" __global__ void axk(AxS S, const " + ti + "* a, " + to + "* o) {\n    const int64_t m = (int64_t)blockIdx.x * blockDim.x + threadIdx.x;\n    if (m >= S.M) return;\n    a += at<" + No +
                   ">(m, S.od, S.os);\n    " + init + "    for (int64_t k = 0; k < S.R; k++) { Acc c; c.v = (" + A + ")a[at<" + Nr + ">(k, S.rd, S.rs)]; c.i = k; merge(r, c); }\n    o[m] = " + fin + ";\n}\n";
        }, (O.n + 255) / 256, 256, {S.data(), &in, &res}, {{out->buf, true}, {a->buf, false}});
        return;
    }
    Value tmp = gpuBuffer(I, a->dev, GT::BufU8, O.n * G * 16, false);
    { GT t; int64_t n; gpuBufferInfo(I, tmp, t, n, mid.p); }
    gpuRun(I, a->dev, nm, "r2:" + id, [&] {
        return common + dims + "extern \"C\" __global__ void axk(AxS S, const " + ti + "* a, Acc* o) {\n    static __shared__ Acc sh[256];\n    const int64_t m = blockIdx.x / S.G, j = blockIdx.x % S.G;\n    const int l = threadIdx.x;\n    a += at<" + No +
               ">(m, S.od, S.os);\n    " + init + "    for (int64_t k = j * 256 + l; k < S.R; k += S.G * 256) { Acc c; c.v = (" + A + ")a[at<" + Nr + ">(k, S.rd, S.rs)]; c.i = k; merge(r, c); }\n    sh[l] = r;\n" +
               "    for (int h = 128; h > 0; h >>= 1) { __syncthreads(); if (l < h) { r = sh[l]; merge(r, sh[l + h]); sh[l] = r; } }\n    if (l == 0) o[blockIdx.x] = r;\n}\n";
    }, O.n * G, 256, {S.data(), &in, &mid}, {{tmp, true}, {a->buf, false}});
    int64_t MG[2] = {O.n, G};
    gpuRun(I, a->dev, nm, "r3:" + id, [&] {
        return common + "struct AxS { int64_t M, G; };\nextern \"C\" __global__ void axk(AxS S, const Acc* a, " + to + "* o) {\n    const int64_t m = (int64_t)blockIdx.x * blockDim.x + threadIdx.x;\n    if (m >= S.M) return;\n    " + init +
               "    for (int64_t k = 0; k < S.G; k++) merge(r, a[m * S.G + k]);\n    o[m] = " + fin + ";\n}\n";
    }, (O.n + 255) / 256, 256, {MG, &mid, &res}, {{out->buf, true}, {tmp, false}});
}

// axis: none — wszystkie wymiary, liczba albo krotka
std::vector<bool> axes(Interp& I, const TensorObj* a, const Value& axis, const char* what) {
    std::vector<bool> on(a->d.size(), axis.isNone());
    std::vector<Value> items;
    if (isKind(axis, Kind::Tuple)) items = as<TupleObj>(axis)->items;
    else if (isKind(axis, Kind::List)) items = as<ListObj>(axis)->items;
    else if (!axis.isNone()) items.push_back(axis);
    for (auto& v : items) {
        const int64_t r = (int64_t)a->d.size();
        if (!v.isInt() || v.i < -r || v.i >= r) I.raise("IndexError", std::string(what) + "(): oś " + I.repr(v) + " poza zakresem (tensor ma wymiarów: " + std::to_string(r) + ")");
        on[(size_t)(v.i < 0 ? v.i + r : v.i)] = true;
    }
    return on;
}
Value elemAt(Interp& I, const TensorObj* a, int64_t k);
Value reduce(Interp& I, int op, const Value& self, const Value& axis, bool keep, bool toScalar = true) {
    const TensorObj* a = T(self);
    const std::vector<bool> on = axes(I, a, axis, kRed[op]);
    Shape od, os, rd, rs, shown;
    for (size_t i = 0; i < a->d.size(); i++) {
        (on[i] ? rd : od).push_back(a->d[i]);
        (on[i] ? rs : os).push_back(a->s[i]);
        if (!on[i] || keep) shown.push_back(on[i] ? 1 : a->d[i]);
    }
    int64_t rn = 1;
    for (int64_t x : rd) rn *= x;
    if (op >= RMin && rn == 0) I.raise("ValueError", std::string(kRed[op]) + "() pustego tensora");
    const bool acc = op == RSum || op == RProd;
    const DT outT = op >= RArgMin ? DT::I64 : acc && !dtFloat(a->t) ? DT::I64 : a->t;
    const int ct = acc && a->t == DT::F32 ? 1 : ctOf(a->t);    // sumy f32 są liczone w f64
    Value r = newTensor(I, outT, od, a->dev, false);
    if (T(r)->size()) {
        if (a->dev >= 0) reduceGpu(I, op, ct, a, od, os, rd, rs, T(r));
        else if (ct == 0) reduceCpu<float>(op, a, od, os, rd, rs, T(r));
        else if (ct == 1) reduceCpu<double>(op, a, od, os, rd, rs, T(r));
        else reduceCpu<int64_t>(op, a, od, os, rd, rs, T(r));
    }
    if (shown.empty() && toScalar) return elemAt(I, T(r), 0);
    return viewOf(T(r), shown, denseStrides(shown), 0);
}

// ======================================================================= mnożenie macierzy
template <class C> void matmulCpu(Interp& I, const TensorObj* a, const TensorObj* b, TensorObj* out, int64_t m, int64_t k, int64_t n, const Dims& batch, const int64_t mat[4]) {
    ErrFlag err;
    std::vector<C> A((size_t)(m * k)), B((size_t)(k * n));
    walk(batch, 0, batch.n, [&](const int64_t* off, int64_t cnt) {
        for (int64_t q = 0; q < cnt; q++) {
            const int64_t oa = off[1] + q * batch.s[1][batch.r - 1], ob = off[2] + q * batch.s[2][batch.r - 1], oo = off[0] + q * batch.s[0][batch.r - 1];
            for (int64_t i = 0; i < m; i++) loadRow(a->t, a->host->data(), oa + i * mat[0], mat[1], k, A.data() + i * k);
            for (int64_t i = 0; i < k; i++) loadRow(b->t, b->host->data(), ob + i * mat[2], mat[3], n, B.data() + i * n);
            parallel(m, (double)m * (double)k * (double)n, 1, [&](int64_t i0, int64_t i1) {
                std::vector<C> R((size_t)((i1 - i0) * n), C(0));
                using U = std::conditional_t<std::is_floating_point_v<C>, C, uint64_t>;
                for (int64_t kb = 0; kb < k; kb += 128) {
                    const int64_t ke = std::min(k, kb + 128);
                    for (int64_t i = i0; i < i1; i++) {
                        C* r = R.data() + (i - i0) * n;
                        const C* x = A.data() + i * k;
                        int64_t p = kb;
                        for (; p + 4 <= ke; p += 4) {
                            const U x0 = (U)x[p], x1 = (U)x[p + 1], x2 = (U)x[p + 2], x3 = (U)x[p + 3];
                            const C *b0 = B.data() + p * n, *b1 = b0 + n, *b2 = b1 + n, *b3 = b2 + n;
                            for (int64_t j = 0; j < n; j++) r[j] = (C)((U)r[j] + x0 * (U)b0[j] + x1 * (U)b1[j] + x2 * (U)b2[j] + x3 * (U)b3[j]);
                        }
                        for (; p < ke; p++) { const U x0 = (U)x[p]; const C* b0 = B.data() + p * n; for (int64_t j = 0; j < n; j++) r[j] = (C)((U)r[j] + x0 * (U)b0[j]); }
                    }
                }
                for (int64_t i = i0; i < i1; i++) err.set(storeRow(out->t, out->host->data(), oo + i * n, 1, n, R.data() + (i - i0) * n));
            });
        }
    });
    err.raise(I, "@", out->t);
}
// Kafelki 16 x 16: wątki bloku wczytują do pamięci wspólnej po 16 wierszy i kolumn, więc każdy element jest czytany z karty raz na blok.
void matmulGpu(Interp& I, int ct, const TensorObj* a, const TensorObj* b, TensorObj* out, int64_t m, int64_t k, int64_t n, const Dims& batch, const int64_t mat[4]) {
    const std::string C = ctName(ct), N = std::to_string(batch.r), ta = kDtC[(int)a->t], tb = kDtC[(int)b->t], to = kDtC[(int)out->t];
    const int64_t gm = (m + 15) / 16, gn = (n + 15) / 16;
    std::vector<int64_t> S{m, k, n, gm, gn, mat[0], mat[1], mat[2], mat[3]};
    S.insert(S.end(), batch.d, batch.d + batch.r);
    for (int q = 0; q < 3; q++) S.insert(S.end(), batch.s[q], batch.s[q] + batch.r);
    Slot x, y, z;
    x.p = gpuAddr(I, a); y.p = gpuAddr(I, b); z.p = gpuAddr(I, out);
    gpuRun(I, out->dev, "tensor @", "mm:" + std::to_string(ct) + ":" + std::to_string((int)a->t) + ":" + std::to_string((int)b->t) + ":" + std::to_string((int)out->t) + ":" + N, [&] {
        return std::string(kGpuHelp) + "typedef " + C + " C;\nstruct AxS { int64_t m, k, n, gm, gn, ai, ak, bk, bj, d[" + N + "], s[3][" + N + "]; };\n" +
               "extern \"C\" __global__ void axk(AxS S, const " + ta + "* a, const " + tb + "* b, " + to + "* o) {\n"
               "    static __shared__ C sa[16][16], sb[16][16];\n"
               "    int64_t q = blockIdx.x;\n    const int64_t j0 = q % S.gn * 16; q /= S.gn;\n    const int64_t i0 = q % S.gm * 16; q /= S.gm;\n"
               "    for (int r = " + N + " - 1; r >= 0; r--) { const int64_t e = r ? q % S.d[r] : q; if (r) q /= S.d[r]; o += e * S.s[0][r]; a += e * S.s[1][r]; b += e * S.s[2][r]; }\n"
               "    const int li = threadIdx.x / 16, lj = threadIdx.x % 16;\n    const int64_t i = i0 + li, j = j0 + lj;\n    C sum = 0;\n"
               "    for (int64_t kb = 0; kb < S.k; kb += 16) {\n"
               "        sa[li][lj] = i < S.m && kb + lj < S.k ? (C)a[i * S.ai + (kb + lj) * S.ak] : (C)0;\n"
               "        sb[li][lj] = j < S.n && kb + li < S.k ? (C)b[(kb + li) * S.bk + j * S.bj] : (C)0;\n"
               "        __syncthreads();\n        for (int p = 0; p < 16; p++) sum += sa[li][p] * sb[p][lj];\n        __syncthreads();\n    }\n"
               "    if (i < S.m && j < S.n) o[i * S.n + j] = AxPut<" + to + ">::to(sum);\n}\n";
    }, batch.n * gm * gn, 256, {S.data(), &x, &y, &z}, {{out->buf, true}, {a->buf, false}, {b->buf, false}});
}
Value matmul(Interp& I, const Value& av, const Value& bv) {
    if (!isTensor(av) || !isTensor(bv)) I.raise("TypeError", "tensor @: oba operandy muszą być tensorami, otrzymano '" + I.typeName(av) + "' i '" + I.typeName(bv) + "'");
    const TensorObj *a = T(av), *b = T(bv);
    std::vector<Arg> in{argOf(I, av, "@"), argOf(I, bv, "@")};
    const int dev = sameDevice(I, in, "@");
    Shape ad = a->d, as_ = a->s, bd = b->d, bs = b->s;
    if (ad.empty() || bd.empty()) I.raise("ValueError", "tensor @: operand bez wymiarów (użyj *)");
    if (ad.size() == 1) { ad.insert(ad.begin(), 1); as_.insert(as_.begin(), 0); }
    if (bd.size() == 1) { bd.push_back(1); bs.push_back(0); }
    const size_t ar = ad.size(), br = bd.size();
    const int64_t m = ad[ar - 2], k = ad[ar - 1], n = bd[br - 1];
    if (bd[br - 2] != k) I.raise("ValueError", "tensor @: niezgodne kształty " + shapeStr(a->d) + " i " + shapeStr(b->d));
    const int64_t mat[4] = {as_[ar - 2], as_[ar - 1], bs[br - 2], bs[br - 1]};
    TensorObj ha(g_cls, g_ref), hb(g_cls, g_ref);
    ha.d.assign(ad.begin(), ad.end() - 2); ha.s.assign(as_.begin(), as_.end() - 2);
    hb.d.assign(bd.begin(), bd.end() - 2); hb.s.assign(bs.begin(), bs.end() - 2);
    const Shape bat = broadcast(I, {&ha.d, &hb.d}, "@");
    Shape od = bat;
    od.push_back(m); od.push_back(n);
    DT t = promote(in);
    if (t == DT::Bool) t = DT::I64;
    auto finish = [&](const TensorObj* o) {
        Shape fd = bat;
        if (a->d.size() > 1) fd.push_back(m);
        if (b->d.size() > 1) fd.push_back(n);
        return fd.empty() ? elemAt(I, o, 0) : viewOf(o, fd, denseStrides(fd), o->off);
    };
    // Mały wynik i długi wspólny wymiar (X.T @ y): jeden blok wątków liczyłby prawie szeregowo. Wspólny wymiar jest dzielony
    // na kawałki mnożone równolegle, a ich wyniki są sumowane. i32/u8 pomijam: suma częściowa mogłaby przekroczyć zakres.
    constexpr int64_t kPart = 256;
    int64_t groups = ((m + 15) / 16) * ((n + 15) / 16);
    for (int64_t x : bat) groups *= x;
    if (dev >= 0 && k >= 8 * kPart && bat.size() <= 5 && (t == DT::F32 || t == DT::F64 || t == DT::I64) && groups <= 128) {
        const int64_t parts = k / kPart, rest = k % kPart;
        auto cut = [&](const TensorObj* x, const Shape& d, const Shape& s, int dim, bool tail) {       // dim: wspólny wymiar, liczony od końca
            const size_t r = d.size();
            Shape nd(d.begin(), d.end() - 2), ns(s.begin(), s.end() - 2);
            if (!tail) { nd.push_back(parts); ns.push_back(s[r - dim] * kPart); }
            for (int q = 2; q >= 1; q--) { nd.push_back(q == dim ? (tail ? rest : kPart) : d[r - q]); ns.push_back(s[r - q]); }
            return viewOf(x, nd, ns, x->off + (tail ? parts * kPart * s[r - dim] : 0));
        };
        Value sum = reduce(I, RSum, matmul(I, cut(a, ad, as_, 1, false), cut(b, bd, bs, 2, false)), Value::integer((int64_t)bat.size()), false, false);
        if (rest) sum = binary(I, Add, sum, matmul(I, cut(a, ad, as_, 1, true), cut(b, bd, bs, 2, true)));
        return finish(T(sum));
    }
    Value r = newTensor(I, t, od, dev, false);
    TensorObj* o = T(r);
    Shape sb(o->s.begin(), o->s.end() - 2), sa1 = expandStrides(&ha, bat), sb1 = expandStrides(&hb, bat);
    const Dims D = makeDims(bat, {{&sb, 0}, {&sa1, dev < 0 ? a->off : 0}, {&sb1, dev < 0 ? b->off : 0}});
    if (o->size()) {
        if (dev >= 0) matmulGpu(I, ctOf(t), a, b, o, m, k, n, D, mat);
        else if (ctOf(t) == 0) matmulCpu<float>(I, a, b, o, m, k, n, D, mat);
        else if (ctOf(t) == 1) matmulCpu<double>(I, a, b, o, m, k, n, D, mat);
        else matmulCpu<int64_t>(I, a, b, o, m, k, n, D, mat);
    }
    return finish(o);
}

// ======================================================================= tworzenie
enum Gen { GRand, GRandn, GRange };
uint64_t mix(uint64_t z) { z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull; z = (z ^ (z >> 27)) * 0x94D049BB133111EBull; return z ^ (z >> 31); }
constexpr uint64_t kGold = 0x9E3779B97F4A7C15ull;
uint64_t& seedState() { static uint64_t s = ((uint64_t)std::random_device{}() << 32) ^ std::random_device{}(); return s; }
double unit(uint64_t seed, int64_t i) { return (double)(mix(seed + (uint64_t)(i + 1) * kGold) >> 11) * 0x1p-53; }
// Liczby losowe zależą tylko od ziarna i numeru elementu, więc CPU i karta dają te same wartości.
void generate(Interp& I, TensorObj* o, int kind, const Value& p0, const Value& p1) {
    const int64_t n = o->size();
    if (!n) return;
    const uint64_t seed = kind == GRange ? 0 : (seedState() = mix(seedState() + kGold));
    const bool fl = p0.isFloat() || p1.isFloat();
    if (o->dev >= 0) {
        const std::string to = kDtC[(int)o->t];
        Slot N, S, A, B, P;
        N.i = n; S.i = (int64_t)seed; P.p = gpuAddr(I, o);
        if (fl) { A.f = p0.num(); B.f = p1.num(); } else { A.i = p0.isInt() ? p0.i : 0; B.i = p1.isInt() ? p1.i : 0; }
        gpuRun(I, o->dev, kind == GRand ? "tensor.rand" : kind == GRandn ? "tensor.randn" : "tensor.arange", "gen:" + std::to_string(kind) + (fl ? "f" : "i") + std::to_string((int)o->t), [&] {
            std::string e = kind == GRand ? "u(s, i)" : kind == GRandn ? "::sqrt(-2.0 * ::log(1.0 - u(s, 2 * i))) * ::cos(6.283185307179586 * u(s, 2 * i + 1))" : fl ? "a.f + (double)i * b.f" : "a.i + i * b.i";
            if (kind == GRand && o->t == DT::F32) e = "(float)(axt_mix((uint64_t)s + (uint64_t)(i + 1) * 0x9E3779B97F4A7C15ULL) >> 40) * 0x1p-24f";
            return std::string(kGpuHelp) + "static __forceinline__ __device__ double u(int64_t s, int64_t i) { return (double)(axt_mix((uint64_t)s + (uint64_t)(i + 1) * 0x9E3779B97F4A7C15ULL) >> 11) * 0x1p-53; }\n" +
                   "extern \"C\" __global__ void axk(int64_t n, int64_t s, AxVal a, AxVal b, " + to + "* o) {\n    const int64_t i = (int64_t)blockIdx.x * blockDim.x + threadIdx.x;\n    if (i < n) o[i] = AxPut<" + to + ">::to(" + e + ");\n}\n";
        }, (n + 255) / 256, 256, {&N, &S, &A, &B, &P}, {{o->buf, true}});
        return;
    }
    ErrFlag err;
    parallel(n, (double)n * (kind == GRandn ? 20 : 2), kChunk, [&](int64_t k0, int64_t k1) {
        double f[kChunk];
        int64_t x[kChunk];
        for (int64_t k = k0; k < k1; k += kChunk) {
            const int64_t m = std::min(kChunk, k1 - k);
            const bool ints = kind == GRange && !fl;
            for (int64_t j = 0; j < m; j++) {
                const int64_t i = k + j;
                if (ints) x[j] = p0.i + i * p1.i;
                else if (kind == GRange) f[j] = p0.num() + (double)i * p1.num();
                else if (kind == GRandn) f[j] = std::sqrt(-2.0 * std::log(1.0 - unit(seed, 2 * i))) * std::cos(6.283185307179586 * unit(seed, 2 * i + 1));
                else f[j] = o->t == DT::F32 ? (double)(mix(seed + (uint64_t)(i + 1) * kGold) >> 40) * 0x1p-24 : unit(seed, i);
            }
            err.set(ints ? storeRow(o->t, o->host->data(), k, 1, m, x) : storeRow(o->t, o->host->data(), k, 1, m, f));
        }
    });
    err.raise(I, "arange", o->t);
}
void fill(Interp& I, TensorObj* o, const Value& v) { assign(I, o, v); }

struct Opts { bool typed = false; DT t = DT::F64; int dev = -1; };
// opcje dtype = "f32" (albo tensor.zeros<f32>) i device = gpu
Opts options(Interp& I, const Value& self, Args& a, const std::string& fnName) {
    Opts o;
    std::string dn;
    if (isKind(self, Kind::Str)) dn = as<StrObj>(self)->s;
    for (auto& kv : a.kw) {
        const std::string& k = nameOf(kv.first);
        if (k == "device") o.dev = gpuDevice(I, kv.second.isNone() ? mkStr("cpu") : kv.second);
        else if (k == "dtype") { if (!kv.second.isNone()) dn = isKind(kv.second, Kind::Str) ? as<StrObj>(kv.second)->s : I.typeName(kv.second); }
        else I.raise("TypeError", fnName + "(): nieznany argument '" + k + "' (dtype, device)");
    }
    a.kw.clear();
    if (!dn.empty()) {
        if (!dtParse(dn, o.t)) I.raise("TypeError", fnName + "(): typ elementu '" + dn + "' musi być jednym z: f32, f64, i32, i64, u8, bool");
        o.typed = true;
    }
    return o;
}
Shape shapeArg(Interp& I, const std::vector<Value>& pos, const std::string& fnName) {
    std::vector<Value> it = pos;
    if (pos.size() == 1 && isKind(pos[0], Kind::Tuple)) it = as<TupleObj>(pos[0])->items;
    else if (pos.size() == 1 && isKind(pos[0], Kind::List)) it = as<ListObj>(pos[0])->items;
    Shape d;
    for (auto& v : it) {
        if (v.isFloat() && v.f == std::floor(v.f) && std::fabs(v.f) < 1e15) d.push_back((int64_t)v.f);
        else if (v.isInt()) d.push_back(v.i);
        else I.raise("TypeError", fnName + "(): wymiar musi być liczbą całkowitą, nie '" + I.typeName(v) + "'");
    }
    return d;
}
void fillKind(Interp& I, const Value& v, char kind) {
    TensorObj* o = T(v);
    if (kind == 'r') generate(I, o, GRand, Value(), Value());
    else if (kind == 'n') generate(I, o, GRandn, Value(), Value());
    else if (kind == '1') fill(I, o, Value::integer(1));
}
Value create(Interp& I, const Value& self, Args& a, const char* name, char kind) {
    const std::string fnName = std::string("tensor.") + name;
    Opts o = options(I, self, a, fnName);
    if ((kind == 'r' || kind == 'n') && !dtFloat(o.t)) I.raise("TypeError", fnName + "(): typ elementu musi być f32 albo f64");
    Value v = newTensor(I, o.t, shapeArg(I, a.pos, fnName), o.dev, kind == '0');
    fillKind(I, v, kind);
    if (a.pos.empty()) T(v)->lazy = kind;
    return v;
}
Value tZeros(Interp& I, Value self, Args& a) { return create(I, self, a, "zeros", '0'); }
Value tOnes(Interp& I, Value self, Args& a) { return create(I, self, a, "ones", '1'); }
Value tEmpty(Interp& I, Value self, Args& a) { return create(I, self, a, "empty", 'e'); }
Value tRand(Interp& I, Value self, Args& a) { return create(I, self, a, "rand", 'r'); }
Value tRandn(Interp& I, Value self, Args& a) { return create(I, self, a, "randn", 'n'); }
DT scalarType(const Value& v) { return v.isFloat() ? DT::F64 : v.isInt() ? DT::I64 : DT::Bool; }
Value tFull(Interp& I, Value self, Args& a) {
    Opts o = options(I, self, a, "tensor.full");
    argCount(I, a, 2, 2, "tensor.full");
    argOf(I, a.pos[1], "full");
    if (isTensor(a.pos[1])) I.raise("TypeError", "tensor.full(kształt, wartość): wartość musi być liczbą");
    Value v = newTensor(I, o.typed ? o.t : scalarType(a.pos[1]), shapeArg(I, {a.pos[0]}, "tensor.full"), o.dev, false);
    fill(I, T(v), a.pos[1]);
    return v;
}
Value tArange(Interp& I, Value self, Args& a) {
    Opts o = options(I, self, a, "tensor.arange");
    argCount(I, a, 1, 3, "tensor.arange");
    bool fl = false;
    for (auto& v : a.pos) { if (!v.isInt() && !v.isFloat()) I.raise("TypeError", "tensor.arange(): argumenty muszą być liczbami"); fl = fl || v.isFloat(); }
    Value lo = a.pos.size() > 1 ? a.pos[0] : Value::integer(0), hi = a.pos.size() > 1 ? a.pos[1] : a.pos[0], st = a.pos.size() > 2 ? a.pos[2] : Value::integer(1);
    if (st.num() == 0) I.raise("ValueError", "tensor.arange(): krok nie może być zerem");
    int64_t n;
    if (fl) n = (int64_t)std::max(0.0, std::ceil((hi.num() - lo.num()) / st.num()));
    else { RangeObj r(lo.i, hi.i, st.i); n = r.length(); }
    if (fl) { lo = Value::flt(lo.num()); st = Value::flt(st.num()); }
    Value v = newTensor(I, o.typed ? o.t : fl ? DT::F64 : DT::I64, {n}, o.dev, false);
    generate(I, T(v), GRange, lo, st);
    return v;
}
Value tLinspace(Interp& I, Value self, Args& a) {
    Opts o = options(I, self, a, "tensor.linspace");
    argCount(I, a, 3, 3, "tensor.linspace");
    const double lo = argNum(I, a, 0, "tensor.linspace"), hi = argNum(I, a, 1, "tensor.linspace");
    const int64_t n = argInt(I, a, 2, "tensor.linspace");
    Value v = newTensor(I, o.t, {n}, o.dev, false);
    generate(I, T(v), GRange, Value::flt(lo), Value::flt(n > 1 ? (hi - lo) / (double)(n - 1) : 0));
    return v;
}
Value tEye(Interp& I, Value self, Args& a) {
    Opts o = options(I, self, a, "tensor.eye");
    argCount(I, a, 1, 1, "tensor.eye");
    const int64_t n = argInt(I, a, 0, "tensor.eye");
    Value v = newTensor(I, o.t, {n, n}, o.dev, true);
    Value diag = viewOf(T(v), {n}, {n + 1}, 0);
    fill(I, T(diag), Value::integer(1));
    return v;
}

void listShape(Interp& I, const Value& v, Shape& d, std::vector<Value>& flat, size_t depth) {
    if (v.isNum() || v.isBool()) {
        if (depth != d.size()) I.raise("ValueError", "tensor: zagnieżdżone listy mają różne długości");
        flat.push_back(v);
        return;
    }
    const std::vector<Value>* items = isKind(v, Kind::List) ? &as<ListObj>(v)->items : isKind(v, Kind::Tuple) ? &as<TupleObj>(v)->items : nullptr;
    std::vector<Value> own;
    if (!items) {
        if (isKind(v, Kind::Str) || isTensor(v)) I.raise("TypeError", "tensor: element musi być liczbą, nie '" + I.typeName(v) + "'");
        own = I.toVector(v);
        items = &own;
    }
    if (depth == d.size()) { if (!flat.empty()) I.raise("ValueError", "tensor: zagnieżdżone listy mają różne długości"); d.push_back((int64_t)items->size()); }
    else if (d[depth] != (int64_t)items->size()) I.raise("ValueError", "tensor: zagnieżdżone listy mają różne długości");
    for (auto& x : *items) listShape(I, x, d, flat, depth + 1);
}
void upload(Interp& I, TensorObj* o, const std::vector<char>& bytes) {
    if (o->dev < 0) std::memcpy(o->host->data(), bytes.data(), bytes.size());
    else gpuWrite(I, o->buf, 0, bytes.data(), bytes.size());
}
Value toDevice(Interp& I, const Value& v, int dev);
Value fromData(Interp& I, const Value& data, const Opts& o) {
    if (isTensor(data)) {
        Value r = o.typed && T(data)->t != o.t ? castTo(I, data, o.t) : exec(I, Cast, ctOf(T(data)->t), T(data)->t, {argOf(I, data, "copy")});
        return toDevice(I, r, o.dev);
    }
    Shape d;
    DT t = o.t;
    Value tmp;
    if (isKind(data, Kind::Matrix)) {
        auto* m = as<MatrixObj>(data);
        if (!m->im.empty()) I.raise("TypeError", "tensor: macierze zespolone nie są obsługiwane");
        tmp = newTensor(I, o.typed ? o.t : DT::F64, {m->r, m->c}, -1, false);
        if (storeRow(T(tmp)->t, T(tmp)->host->data(), 0, 1, m->r * m->c, m->d.data())) I.raise("OverflowError", std::string("tensor: wartość poza zakresem typu ") + kDtName[(int)T(tmp)->t]);
        return toDevice(I, tmp, o.dev);
    }
    if (isKind(data, Kind::Bytes)) {
        const std::string& b = as<BytesObj>(data)->data;
        tmp = newTensor(I, DT::U8, {(int64_t)b.size()}, -1, false);
        std::memcpy(T(tmp)->host->data(), b.data(), b.size());
        return toDevice(I, o.typed && o.t != DT::U8 ? castTo(I, tmp, o.t) : tmp, o.dev);
    }
    std::vector<Value> flat;
    listShape(I, data, d, flat, 0);
    if (!o.typed) {
        bool fl = flat.empty(), in = false;
        for (auto& v : flat) { fl = fl || v.isFloat(); in = in || v.isInt(); }
        t = fl ? DT::F64 : in ? DT::I64 : DT::Bool;
    }
    tmp = newTensor(I, t, d, -1, false);
    char* base = T(tmp)->host->data();
    for (size_t k = 0; k < flat.size(); k++) {
        const Value& v = flat[k];
        int bad;
        if (v.isFloat()) {
            if (!dtFloat(t) && t != DT::Bool) I.raise("TypeError", std::string("tensor: liczba float w tensorze ") + kDtName[(int)t]);
            bad = storeRow<double>(t, base, (int64_t)k, 1, 1, &v.f);
        } else { const int64_t x = v.isInt() ? v.i : v.b; bad = storeRow<int64_t>(t, base, (int64_t)k, 1, 1, &x); }
        if (bad) I.raise("OverflowError", "tensor: wartość " + I.repr(v) + " poza zakresem typu " + kDtName[(int)t]);
    }
    return toDevice(I, tmp, o.dev);
}
Value tCtor(Interp& I, Value self, Args& a) {
    Opts o = options(I, self, a, "tensor");
    argCount(I, a, 1, 1, "tensor");
    return fromData(I, a.pos[0], o);
}
Value tSeed(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "tensor.seed");
    seedState() = mix((uint64_t)argInt(I, a, 0, "tensor.seed") + kGold);
    return Value();
}
Value tFromBuffer(Interp& I, Value, Args& a) {
    if (a.pos.empty() || !isGpuBuffer(a.pos[0])) I.raise("TypeError", "tensor.from_buffer(bufor, wymiary...): pierwszym argumentem musi być buffer<T>");
    GT t; int64_t n; unsigned long long p;
    const int dev = gpuBufferInfo(I, a.pos[0], t, n, p);
    Shape d = a.pos.size() > 1 ? shapeArg(I, std::vector<Value>(a.pos.begin() + 1, a.pos.end()), "tensor.from_buffer") : Shape{n};
    int64_t k = 1;
    for (int64_t x : d) k *= x;
    if (k != n || std::any_of(d.begin(), d.end(), [](int64_t x) { return x < 0; })) I.raise("ValueError", "tensor.from_buffer(): kształt " + shapeStr(d) + " nie pasuje do bufora o rozmiarze " + std::to_string(n));
    auto o = makeObj<TensorObj>(g_cls, g_ref);
    o->t = (DT)((int)t - (int)GT::BufF32); o->dev = dev; o->buf = a.pos[0]; o->d = d; o->s = denseStrides(d);
    return Value::obj(o);
}

// ======================================================================= dostęp do elementów i widoki
Value elemOf(DT t, const char* p) {
    switch (t) {
        case DT::F32: { float x; std::memcpy(&x, p, 4); return Value::flt(x); }
        case DT::F64: { double x; std::memcpy(&x, p, 8); return Value::flt(x); }
        case DT::I32: { int32_t x; std::memcpy(&x, p, 4); return Value::integer(x); }
        case DT::I64: { int64_t x; std::memcpy(&x, p, 8); return Value::integer(x); }
        case DT::U8: return Value::integer((uint8_t)*p);
        default: return Value::boolean(*p != 0);
    }
}
Value elemAt(Interp& I, const TensorObj* a, int64_t k) {
    if (a->dev < 0) return elemOf(a->t, a->at(a->off + k));
    char b[8];
    gpuRead(I, a->buf, (a->off + k) * (int64_t)dtSize(a->t), b, dtSize(a->t));
    return elemOf(a->t, b);
}
// dane po kolei (kopia); z karty: jeden odczyt
std::vector<char> download(Interp& I, const Value& v) {
    Value c = contig(I, v);
    const TensorObj* a = T(c);
    const size_t es = dtSize(a->t);
    std::vector<char> out((size_t)a->size() * es);
    if (out.empty()) return out;
    if (a->dev < 0) std::memcpy(out.data(), a->at(a->off), out.size());
    else gpuRead(I, a->buf, a->off * (int64_t)es, out.data(), out.size());
    return out;
}
Value toDevice(Interp& I, const Value& v, int dev) {
    const TensorObj* a = T(v);
    if (a->dev == dev) return v;
    if (a->dev >= 0 && dev >= 0) {                             // karta -> karta
        Value c = contig(I, v);
        GT t; int64_t n; unsigned long long p;
        gpuBufferInfo(I, T(c)->buf, t, n, p);
        if (n != T(c)->size()) c = exec(I, Cast, ctOf(a->t), a->t, {argOf(I, v, "to")});
        auto o = makeObj<TensorObj>(g_cls, g_ref);
        o->t = a->t; o->dev = dev; o->d = a->d; o->s = denseStrides(a->d);
        o->buf = gpuCopyTo(I, T(c)->buf, dev);
        return Value::obj(o);
    }
    Value r = newTensor(I, a->t, a->d, dev, false);
    if (dev < 0) { std::vector<char> b = download(I, v); if (!b.empty()) std::memcpy(T(r)->host->data(), b.data(), b.size()); }
    else {
        Value c = contig(I, v);
        const size_t n = (size_t)a->size() * dtSize(a->t);
        if (n) gpuWrite(I, T(r)->buf, 0, T(c)->at(T(c)->off), n);
    }
    return r;
}

int64_t normAxisIndex(Interp& I, int64_t i, int64_t n) {
    const int64_t k = i < 0 ? i + n : i;
    if (k < 0 || k >= n) I.raise("IndexError", "indeks tensora " + std::to_string(i) + " poza zakresem (rozmiar wymiaru: " + std::to_string(n) + ")");
    return k;
}
// widok wybrany indeksami, wycinkami a:b:k i none (nowy wymiar)
Value select(Interp& I, const TensorObj* a, const Value& key) {
    const Value* ks = &key;
    size_t n = 1;
    if (isKind(key, Kind::Tuple)) { ks = as<TupleObj>(key)->items.data(); n = as<TupleObj>(key)->items.size(); }
    Shape d, s;
    int64_t off = a->off;
    size_t ax_ = 0;
    for (size_t j = 0; j < n; j++) {
        const Value& k = ks[j];
        if (k.isNone()) { d.push_back(1); s.push_back(0); continue; }
        if (ax_ >= a->d.size()) I.raise("IndexError", "za dużo indeksów: tensor ma wymiarów: " + std::to_string(a->d.size()));
        const int64_t dim = a->d[ax_], st = a->s[ax_];
        if (k.isInt()) off += normAxisIndex(I, k.i, dim) * st;
        else if (isKind(k, Kind::Slice)) {
            auto* sl = as<SliceObj>(k);
            auto bound = [&](const Value& v, int64_t def, int64_t lo, int64_t hi) {
                if (v.isNone()) return def;
                if (!v.isInt()) I.raise("TypeError", "granice wycinka muszą być liczbami całkowitymi");
                return std::clamp<int64_t>(v.i < 0 ? v.i + dim : v.i, lo, hi);
            };
            const int64_t step = sl->step.isNone() ? 1 : sl->step.isInt() ? sl->step.i : 0;
            if (step == 0) I.raise("ValueError", "krok wycinka nie może być zerem");
            const int64_t lo = step > 0 ? bound(sl->lo, 0, 0, dim) : bound(sl->lo, dim - 1, -1, dim - 1);
            const int64_t hi = step > 0 ? bound(sl->hi, dim, 0, dim) : bound(sl->hi, -1, -1, dim - 1);
            const int64_t len = step > 0 ? (hi > lo ? (hi - lo + step - 1) / step : 0) : (lo > hi ? (lo - hi - step - 1) / -step : 0);
            if (len) off += lo * st;
            d.push_back(len); s.push_back(st * step);
        } else I.raise("TypeError", "indeks tensora musi być liczbą całkowitą, wycinkiem albo maską bool, nie '" + I.typeName(k) + "'");
        ax_++;
    }
    for (; ax_ < a->d.size(); ax_++) { d.push_back(a->d[ax_]); s.push_back(a->s[ax_]); }
    return viewOf(a, std::move(d), std::move(s), off);
}
bool isMask(const Value& k) { return isTensor(k) && T(k)->t == DT::Bool; }
Value tGet(Interp& I, Value self, Args& a) {
    const TensorObj* t = T(self);
    const Value& k = a.pos.at(0);
    if (k.isInt() && t->d.size() == 1) return elemAt(I, t, normAxisIndex(I, k.i, t->d[0]) * t->s[0]);
    if (isKind(k, Kind::Tuple) && as<TupleObj>(k)->items.size() == t->d.size()) {
        auto& it = as<TupleObj>(k)->items;
        if (std::all_of(it.begin(), it.end(), [](const Value& x) { return x.isInt(); })) {
            int64_t off = 0;
            for (size_t i = 0; i < it.size(); i++) off += normAxisIndex(I, it[i].i, t->d[i]) * t->s[i];
            return elemAt(I, t, off);
        }
    }
    if (isMask(k)) {
        const TensorObj* m = T(k);
        if (m->d != t->d) I.raise("ValueError", "maska ma kształt " + shapeStr(m->d) + ", a tensor " + shapeStr(t->d));
        if (t->dev >= 0) I.raise("NotImplementedError", "wybór elementów maską nie działa na karcie — użyj tensor.where(maska, t, 0) albo t.to(cpu)");
        if (m->dev >= 0) I.raise("ValueError", "maska jest na karcie, a tensor na CPU — przenieś ją: .to(cpu)");
        const std::vector<char> mk = download(I, k), src = download(I, self);
        const size_t es = dtSize(t->t);
        const int64_t n = (int64_t)std::count_if(mk.begin(), mk.end(), [](char c) { return c != 0; });
        Value r = newTensor(I, t->t, {n}, -1, false);
        char* o = T(r)->host->data();
        for (size_t i = 0; i < mk.size(); i++) if (mk[i]) { std::memcpy(o, &src[i * es], es); o += es; }
        return r;
    }
    return select(I, t, k);
}
Value tSet(Interp& I, Value self, Args& a) {
    TensorObj* t = T(self);
    const Value& k = a.pos.at(0);
    Value v = a.pos.at(1);
    if (isKind(v, Kind::List) || isKind(v, Kind::Tuple) || isKind(v, Kind::Matrix)) {
        Opts o;
        o.typed = !dtFloat(t->t) ? false : true;
        o.t = t->t;
        o.dev = t->dev;
        v = fromData(I, v, o);
    }
    if (isMask(k)) {
        if (T(k)->d != t->d) I.raise("ValueError", "maska ma kształt " + shapeStr(T(k)->d) + ", a tensor " + shapeStr(t->d));
        assign(I, t, where(I, k, v, self));
        return Value();
    }
    if (t->dev < 0 && k.isInt() && t->d.size() == 1 && !isTensor(v)) {      // szybka ścieżka: jeden element
        const int64_t at = t->off + normAxisIndex(I, k.i, t->d[0]) * t->s[0];
        if (v.isFloat() && t->t == DT::F64) { *reinterpret_cast<double*>(t->at(at)) = v.f; return Value(); }
        if (v.isFloat() && t->t == DT::F32) { *reinterpret_cast<float*>(t->at(at)) = (float)v.f; return Value(); }
        if (v.isInt() && t->t == DT::I64) { *reinterpret_cast<int64_t*>(t->at(at)) = v.i; return Value(); }
    }
    Value w = select(I, t, k);
    assign(I, T(w), v);
    return Value();
}

// ======================================================================= metody
bool flagArg(Interp& I, Args& a, const char* name) { const Value* v = a.getKw(intern(name)); return v && I.truthy(*v); }
Value axisArg(Interp& I, Args& a, const char* fnName) {
    for (auto& kv : a.kw) if (nameOf(kv.first) != "axis" && nameOf(kv.first) != "keepdims") I.raise("TypeError", std::string(fnName) + "(): nieznany argument '" + nameOf(kv.first) + "' (axis, keepdims)");
    if (a.pos.size() > 1) I.raise("TypeError", std::string(fnName) + "(): za dużo argumentów (axis, keepdims)");
    return argOrKw(a, 0, "axis");
}
template <int R> Value mReduce(Interp& I, Value self, Args& a) { Value ax_ = axisArg(I, a, kRed[R]); return reduce(I, R, self, ax_, flagArg(I, a, "keepdims")); }
Value scalarOr(Interp& I, const Value& v, bool full) { return full ? elemAt(I, T(v), 0) : v; }
Value meanOf(Interp& I, const Value& self, const Value& axis, bool keep) {
    const TensorObj* a = T(self);
    int64_t n = 1;
    const auto on = axes(I, a, axis, "mean");
    for (size_t i = 0; i < on.size(); i++) if (on[i]) n *= a->d[i];
    if (!n) I.raise("ValueError", "mean() pustego tensora");
    return binary(I, Div, reduce(I, RSum, self, axis, keep, false), Value::integer(n));
}
bool fullResult(const Value& v) { return T(v)->d.empty(); }
Value mMean(Interp& I, Value self, Args& a) { Value ax_ = axisArg(I, a, "mean"); Value r = meanOf(I, self, ax_, flagArg(I, a, "keepdims")); return scalarOr(I, r, fullResult(r)); }
Value varOf(Interp& I, const Value& self, Args& a, const char* fnName) {
    Value ax_ = axisArg(I, a, fnName);
    Value d = binary(I, Sub, self, meanOf(I, self, ax_, true));
    return meanOf(I, binary(I, Mul, d, d), ax_, flagArg(I, a, "keepdims"));
}
Value mVar(Interp& I, Value self, Args& a) { Value r = varOf(I, self, a, "var"); return scalarOr(I, r, fullResult(r)); }
Value mStd(Interp& I, Value self, Args& a) { Value r = unary(I, Sqrt, varOf(I, self, a, "std")); return scalarOr(I, r, fullResult(r)); }
Value anyAll(Interp& I, const Value& self, Args& a, int red, const char* fnName) {
    Value ax_ = axisArg(I, a, fnName);
    if (T(self)->size() == 0) return Value::boolean(red == RMin);
    return reduce(I, red, T(self)->t == DT::Bool ? self : binary(I, Ne, self, Value::integer(0)), ax_, flagArg(I, a, "keepdims"));
}
Value mAny(Interp& I, Value self, Args& a) { return anyAll(I, self, a, RMax, "any"); }
Value mAll(Interp& I, Value self, Args& a) { return anyAll(I, self, a, RMin, "all"); }
template <int O> Value mUnary(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, kOp[O].name); return unary(I, O, self); }

Value mTo(Interp& I, Value self, Args& a) { argCount(I, a, 1, 1, "to"); return toDevice(I, self, gpuDevice(I, a.pos[0])); }
Value mCopy(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "copy"); return exec(I, Cast, ctOf(T(self)->t), T(self)->t, {argOf(I, self, "copy")}); }
Value mAstype(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "astype");
    DT t;
    const std::string n = isKind(a.pos[0], Kind::Str) ? as<StrObj>(a.pos[0])->s : isKind(a.pos[0], Kind::Class) ? as<ClassObj>(a.pos[0])->name : "";
    if (!dtParse(n, t)) I.raise("TypeError", "astype(): typ elementu musi być jednym z: \"f32\", \"f64\", \"i32\", \"i64\", \"u8\", \"bool\"");
    return T(self)->t == t ? self : castTo(I, self, t);
}
Value reshapeTo(Interp& I, const Value& self, Shape d) {
    int64_t known = 1, n = T(self)->size();
    int free = -1;
    for (size_t i = 0; i < d.size(); i++) {
        if (d[i] == -1 && free < 0) free = (int)i;
        else if (d[i] < 0) I.raise("ValueError", "reshape(): niepoprawny kształt " + shapeStr(d));
        else known *= d[i];
    }
    if (free >= 0 && known && n % known == 0) { d[(size_t)free] = n / known; known *= d[(size_t)free]; }
    if (known != n || (free >= 0 && d[(size_t)free] < 0)) I.raise("ValueError", "reshape(): tensora " + shapeStr(T(self)->d) + " nie można ułożyć w kształt " + shapeStr(d));
    if (d.size() > kMaxDims) I.raise("ValueError", "tensor może mieć najwyżej 8 wymiarów");
    Value c = contig(I, self);
    return viewOf(T(c), d, denseStrides(d), T(c)->off);
}
Value mReshape(Interp& I, Value self, Args& a) { return reshapeTo(I, self, shapeArg(I, a.pos, "reshape")); }
Value mFlatten(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "flatten"); return reshapeTo(I, self, {T(self)->size()}); }
Value transposeTo(Interp& I, const TensorObj* t, const Shape& p) {
    std::vector<bool> seen(t->d.size(), false);
    Shape d, s;
    for (int64_t x : p) {
        const int64_t k = x < 0 ? x + (int64_t)t->d.size() : x;
        if (k < 0 || k >= (int64_t)t->d.size() || seen[(size_t)k] || p.size() != t->d.size()) I.raise("ValueError", "transpose(): " + shapeStr(p) + " nie jest kolejnością wymiarów tensora " + shapeStr(t->d));
        seen[(size_t)k] = true;
        d.push_back(t->d[(size_t)k]); s.push_back(t->s[(size_t)k]);
    }
    return viewOf(t, d, s, t->off);
}
Value reversed(Interp& I, const TensorObj* t) {
    Shape p;
    for (size_t i = t->d.size(); i-- > 0;) p.push_back((int64_t)i);
    return transposeTo(I, t, p);
}
Value mTranspose(Interp& I, Value self, Args& a) { return a.pos.empty() ? reversed(I, T(self)) : transposeTo(I, T(self), shapeArg(I, a.pos, "transpose")); }
Value mSqueeze(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 1, "squeeze");
    const TensorObj* t = T(self);
    const auto on = axes(I, t, a.pos.empty() ? Value() : a.pos[0], "squeeze");
    Shape d, s;
    for (size_t i = 0; i < t->d.size(); i++) {
        if (on[i] && t->d[i] == 1) continue;
        if (on[i] && !a.pos.empty()) I.raise("ValueError", "squeeze(): wymiar " + std::to_string(i) + " ma rozmiar " + std::to_string(t->d[i]));
        d.push_back(t->d[i]); s.push_back(t->s[i]);
    }
    return viewOf(t, d, s, t->off);
}
Value mUnsqueeze(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "unsqueeze");
    const TensorObj* t = T(self);
    int64_t k = argInt(I, a, 0, "unsqueeze");
    const int64_t r = (int64_t)t->d.size();
    if (k < 0) k += r + 1;
    if (k < 0 || k > r) I.raise("IndexError", "unsqueeze(): oś poza zakresem");
    Shape d = t->d, s = t->s;
    d.insert(d.begin() + k, 1); s.insert(s.begin() + k, 0);
    return viewOf(t, d, s, t->off);
}
Value nest(const TensorObj* t, const std::vector<char>& b, size_t dim, size_t& at) {
    if (dim == t->d.size()) { Value v = elemOf(t->t, &b[at]); at += dtSize(t->t); return v; }
    std::vector<Value> out;
    out.reserve((size_t)t->d[dim]);
    for (int64_t i = 0; i < t->d[dim]; i++) out.push_back(nest(t, b, dim + 1, at));
    return mkList(out);
}
Value mToList(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "to_list");
    const std::vector<char> b = download(I, self);
    size_t at = 0;
    return nest(T(self), b, 0, at);
}
Value toMatrix(Interp& I, const Value& self, int64_t r, int64_t c) {
    const std::vector<char> b = download(I, self);
    Value m = mkMatrix(r, c, 0);
    if (r * c) loadRow(T(self)->t, b.data(), 0, 1, r * c, as<MatrixObj>(m)->d.data());
    return m;
}
Value mToMatrix(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "to_matrix");
    const TensorObj* t = T(self);
    if (t->d.size() > 2) I.raise("ValueError", "to_matrix(): tensor ma więcej niż 2 wymiary");
    return toMatrix(I, self, t->d.size() == 2 ? t->d[0] : 1, t->d.empty() ? 1 : t->d.back());
}
Value mItem(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "item");
    if (T(self)->size() != 1) I.raise("ValueError", "item(): tensor ma " + std::to_string(T(self)->size()) + " elementów, a nie jeden");
    return elemAt(I, T(self), 0);
}
Value mFill(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "fill");
    if (isTensor(a.pos[0])) I.raise("TypeError", "fill(): wartość musi być liczbą");
    fill(I, T(self), a.pos[0]);
    return Value();
}
Value mBuffer(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "buffer");
    const TensorObj* t = T(self);
    if (t->dev < 0) I.raise("TypeError", "buffer(): tensor jest na CPU — przenieś go na kartę: .to(gpu)");
    GT g; int64_t n; unsigned long long p;
    gpuBufferInfo(I, t->buf, g, n, p);
    if (t->off || n != t->size() || !contiguous(t)) I.raise("ValueError", "buffer(): tensor jest widokiem części bufora — użyj .copy().buffer()");
    return t->buf;
}
Value mClip(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "clip");
    Value r = a.pos[0].isNone() ? self : binary(I, Max, self, a.pos[0]);
    return a.pos[1].isNone() ? r : binary(I, Min, r, a.pos[1]);
}
Value mDot(Interp& I, Value self, Args& a) { argCount(I, a, 1, 1, "dot"); return matmul(I, self, a.pos[0]); }
Value mLen(Interp& I, Value self, Args&) {
    if (T(self)->d.empty()) I.raise("TypeError", "len(): tensor nie ma wymiarów");
    return Value::integer(T(self)->d[0]);
}
Value mIter(Interp& I, Value self, Args& a) {
    const TensorObj* t = T(self);
    if (t->d.empty()) I.raise("TypeError", "tensor bez wymiarów nie jest iterowalny");
    if (t->d.size() == 1) return mToList(I, self, a);
    std::vector<Value> rows;
    for (int64_t i = 0; i < t->d[0]; i++) rows.push_back(select(I, t, Value::integer(i)));
    return mkList(rows);
}
Value mBool(Interp& I, Value self, Args&) {
    if (T(self)->size() != 1) I.raise("ValueError", "wartość logiczna tensora o " + std::to_string(T(self)->size()) + " elementach jest niejednoznaczna — użyj any() albo all()");
    return Value::boolean(I.truthy(elemAt(I, T(self), 0)));
}
Value mFloat(Interp& I, Value self, Args& a) { Value v = mItem(I, self, a); return Value::flt(v.isBool() ? v.b : v.num()); }
Value mInt(Interp& I, Value self, Args& a) { Value v = mItem(I, self, a); return v.isFloat() ? Value::integer((int64_t)v.f) : v.isBool() ? Value::integer(v.b) : v; }

std::string elemText(Interp& I, const Value& v, DT t) {
    if (t != DT::F32 || !std::isfinite(v.f)) return I.repr(v);
    char b[40];
    for (int p = 6; p <= 9; p++) { std::snprintf(b, sizeof b, "%.*g", p, v.f); if (std::strtof(b, nullptr) == (float)v.f) break; }
    return I.repr(Value::flt(std::strtod(b, nullptr)));
}
// skrót: z każdego dużego wymiaru po 3 pierwsze i 3 ostatnie pozycje
void render(Interp& I, const TensorObj* t, size_t dim, int64_t off, bool cut, std::string& s) {
    if (dim == t->d.size()) { s += elemText(I, elemOf(t->t, t->at(off)), t->t); return; }
    s += "[";
    const int64_t n = t->d[dim];
    for (int64_t i = 0; i < n; i++) {
        if (i) s += dim + 1 < t->d.size() ? ",\n" + std::string(8 + dim, ' ') : ", ";
        if (cut && n > 8 && i == 3) { s += "..."; i = n - 4; continue; }
        render(I, t, dim + 1, off + i * t->s[dim], cut, s);
    }
    s += "]";
}
Value mRepr(Interp& I, Value self, Args&) {
    const TensorObj* t = T(self);
    Value h = self;
    const bool cut = t->size() > 200;
    if (t->dev >= 0) {
        if (cut) {                    // z karty tylko brzegi: resztę pomija skrót
            return mkStr("tensor<" + std::string(kDtName[(int)t->t]) + ">(kształt " + shapeStr(t->d) + ", device = \"" + devStr(t->dev) + "\")");
        }
        h = toDevice(I, self, -1);
    }
    std::string s = "tensor(";
    render(I, T(h), 0, T(h)->off, cut, s);
    if (t->size() == 0) s += ", kształt " + shapeStr(t->d);
    if (t->t != DT::F64 && t->t != DT::I64 && t->t != DT::Bool) s += std::string(", dtype = \"") + kDtName[(int)t->t] + "\"";
    if (t->dev >= 0) s += ", device = \"" + devStr(t->dev) + "\"";
    return mkStr(s + ")");
}

// ---- funkcje tensor.*
Value tWhere(Interp& I, Value, Args& a) { argCount(I, a, 3, 3, "tensor.where"); return where(I, a.pos[0], a.pos[1], a.pos[2]); }
template <int O> Value tPair(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, kOp[O].name);
    if (!isTensor(a.pos[0]) && !isTensor(a.pos[1])) I.raise("TypeError", std::string("tensor.") + kOp[O].name + "(): co najmniej jeden argument musi być tensorem");
    return binary(I, O, a.pos[0], a.pos[1]);
}
std::vector<Value> tensorList(Interp& I, Args& a, const char* fnName) {
    argCount(I, a, 1, 2, fnName);
    std::vector<Value> xs = I.toVector(a.pos[0]);
    if (xs.empty()) I.raise("ValueError", std::string(fnName) + "(): pusta lista");
    for (auto& x : xs) if (!isTensor(x)) I.raise("TypeError", std::string(fnName) + "(): oczekiwano listy tensorów");
    return xs;
}
Value concat(Interp& I, const std::vector<Value>& xs, const Value& axis) {
    const TensorObj* f = T(xs[0]);
    if (f->d.empty()) I.raise("ValueError", "tensor.concat(): tensor bez wymiarów");
    const auto on = axes(I, f, axis, "concat");
    size_t k = 0;
    while (!on[k]) k++;
    std::vector<Arg> in;
    Shape d = f->d;
    d[k] = 0;
    for (auto& x : xs) {
        Shape e = T(x)->d;
        if (e.size() != d.size()) I.raise("ValueError", "tensor.concat(): tensory mają różną liczbę wymiarów");
        const int64_t n = e[k];
        e[k] = d[k];
        if (e != d) I.raise("ValueError", "tensor.concat(): niezgodne kształty " + shapeStr(f->d) + " i " + shapeStr(T(x)->d));
        d[k] += n;
        in.push_back(argOf(I, x, "concat"));
    }
    Value r = newTensor(I, promote(in), d, sameDevice(I, in, "concat"), false);
    int64_t at = 0;
    for (auto& x : xs) {
        Shape e = T(x)->d;
        Value w = viewOf(T(r), e, T(r)->s, T(r)->off + at * T(r)->s[k]);
        assign(I, T(w), x);
        at += e[k];
    }
    return r;
}
Value tConcat(Interp& I, Value, Args& a) { Value ax_ = argOrKw(a, 1, "axis", Value::integer(0)); a.kw.clear(); return concat(I, tensorList(I, a, "tensor.concat"), ax_); }
Value tStack(Interp& I, Value, Args& a) {
    Value ax_ = argOrKw(a, 1, "axis", Value::integer(0));
    a.kw.clear();
    std::vector<Value> xs = tensorList(I, a, "tensor.stack");
    for (auto& x : xs) { Args u; u.pos.push_back(ax_); x = mUnsqueeze(I, x, u); }
    return concat(I, xs, ax_);
}
// wszystkie |a - b| <= atol + rtol * |b|
Value tAllclose(Interp& I, Value, Args& a) {
    const Value rt = kw(a, "rtol", Value::flt(1e-5)), at = kw(a, "atol", Value::flt(1e-8));
    a.kw.clear();
    argCount(I, a, 2, 2, "tensor.allclose");
    if (!isTensor(a.pos[0]) && !isTensor(a.pos[1])) I.raise("TypeError", "tensor.allclose(): co najmniej jeden argument musi być tensorem");
    const Value b = isTensor(a.pos[1]) ? unary(I, Abs, a.pos[1]) : Value::flt(std::fabs(a.pos[1].num()));
    const Value lim = isTensor(b) ? binary(I, Add, binary(I, Mul, b, rt), at) : Value::flt(b.f * rt.num() + at.num());
    Args none;
    return mAll(I, binary(I, Le, unary(I, Abs, binary(I, Sub, a.pos[0], a.pos[1])), lim), none);
}

// ---- właściwości
Value gShape(Interp&, Value self, Args&) { std::vector<Value> v; for (int64_t x : T(self)->d) v.push_back(Value::integer(x)); return mkTuple(v); }
Value gNdim(Interp&, Value self, Args&) { return Value::integer((int64_t)T(self)->d.size()); }
Value gSize(Interp&, Value self, Args&) { return Value::integer(T(self)->size()); }
Value gDtype(Interp&, Value self, Args&) { return mkStr(kDtName[(int)T(self)->t]); }
Value gDevice(Interp&, Value self, Args&) { return mkStr(devStr(T(self)->dev)); }
Value gT(Interp& I, Value self, Args&) { return reversed(I, T(self)); }

} // namespace

// ======================================================================= dla interpretera
bool isTensor(const Value& v) { return isKind(v, Kind::Instance) && as<InstanceObj>(v)->cls == g_cls && g_cls; }

Value tensorBinop(Interp& I, int op, const Value& a, const Value& b) {
    int o;
    switch (op) {
        case OP_ADD: o = Add; break;
        case OP_SUB: o = Sub; break;
        case OP_MUL: case OP_EMUL: o = Mul; break;
        case OP_DIV: case OP_EDIV: o = Div; break;
        case OP_FLOORDIV: o = FloorDiv; break;
        case OP_MOD: o = Mod; break;
        case OP_POW: case OP_EPOW: o = Pow; break;
        case OP_MATMUL: return matmul(I, a, b);
        case OP_BAND: o = And; break;
        case OP_BOR: o = Or; break;
        case OP_BXOR: o = Xor; break;
        case OP_SHL: o = Shl; break;
        case OP_SHR: o = Shr; break;
        case OP_EQ: case OP_NE:       // porównanie z czymś, co nie jest liczbą ani tensorem: zwykłe true / false
            for (auto* v : {&a, &b}) if (!isTensor(*v) && !v->isNum() && !v->isBool()) return Value::boolean(op == OP_NE);
            o = op == OP_EQ ? Eq : Ne;
            break;
        case OP_LT: o = Lt; break;
        case OP_LE: o = Le; break;
        case OP_GT: o = Gt; break;
        default: o = Ge; break;
    }
    return binary(I, o, a, b);
}
Value tensorUnop(Interp& I, int op, const Value& a) { return op == OP_POS ? a : unary(I, op == OP_NEG ? Neg : Inv, a); }

// v: tensor<T, d1, ...>; tensor.zeros() bez kształtu dostaje go z deklaracji (conv)
bool tensorCheck(Interp& I, const Value& v, TypeNode* t, const EnvRef& env, Value* conv) {
    if (!isTensor(v)) return false;
    if (t->args.empty()) return true;
    const TensorObj* o = T(v);
    DT want;
    const bool known = dtParse(I.canonType(t->args[0], env, 0, true), want);
    Shape d;
    for (size_t i = 1; i < t->args.size(); i++) {
        const std::string& n = t->args[i]->name;
        int64_t x = -1;               // ?, parametr typu
        if (!n.empty() && n.find_first_not_of("0123456789") == std::string::npos && n.size() < 16) x = std::stoll(n);
        else if (n != "?") for (Env* e = env.get(); e; e = e->parent.get()) if (Var* var = e->find(intern(n))) { if (var->v.isInt()) x = var->v.i; break; }
        d.push_back(x);
    }
    if (o->lazy && o->d.empty() && !d.empty()) {
        if (std::find(d.begin(), d.end(), -1) != d.end()) return false;
        if (conv) {
            Value r = newTensor(I, known ? want : o->t, d, o->dev, o->lazy == '0');
            fillKind(I, r, o->lazy);
            *conv = r;
        }
        return true;
    }
    if (known && o->t != want) return false;
    if (t->args.size() == 1) return true;
    if (d.size() != o->d.size()) return false;
    for (size_t i = 0; i < d.size(); i++) if (d[i] >= 0 && d[i] != o->d[i]) return false;
    return true;
}
// deklaracja bez wartości: zera (tylko gdy wszystkie wymiary są liczbami)
Value tensorZero(Interp& I, TypeNode* t) {
    DT dt;
    Shape d;
    if (t->args.size() < 2 || !dtParse(t->args[0]->name, dt)) return Value();
    for (size_t i = 1; i < t->args.size(); i++) {
        const std::string& n = t->args[i]->name;
        if (n.empty() || n.size() > 15 || n.find_first_not_of("0123456789") != std::string::npos) return Value();
        d.push_back(std::stoll(n));
    }
    return newTensor(I, dt, d, -1, true);
}
Value tensorSpecialize(Interp& I, const Value& fn_, const std::string& dtype) {
    DT t;
    if (!dtParse(dtype, t)) I.raise("TypeError", "tensor<" + dtype + ">: typ elementu musi być jednym z: f32, f64, i32, i64, u8, bool");
    const bool cls = isKind(fn_, Kind::Class);
    auto b = makeObj<BuiltinObj>(cls ? std::string("tensor") : as<BuiltinObj>(fn_)->name, cls ? tCtor : as<BuiltinObj>(fn_)->fn);
    b->data = mkStr(kDtName[(int)t]);
    return Value::obj(b);
}
Value tensorFlat(Interp& I, const Value& v) {
    if (T(v)->dev >= 0) I.raise("TypeError", "funkcja elementowa liczy na CPU, a tensor jest na karcie " + devStr(T(v)->dev) + " — użyj kernela @cuda albo .to(cpu)");
    return toMatrix(I, v, 1, T(v)->size());
}
Value tensorLike(Interp& I, const Value& m, const Value& like, const std::string& dtype) {
    DT t = DT::F64;
    dtParse(dtype, t);
    Value r = newTensor(I, t, T(like)->d, -1, false);
    if (storeRow(t, T(r)->host->data(), 0, 1, T(r)->size(), as<MatrixObj>(m)->d.data())) I.raise("OverflowError", "wynik poza zakresem typu " + dtype);
    return r;
}

Value tensorBuffer(const Value& v) { return T(v)->buf; }
int tensorView(const Value& v, int& dtype, int64_t& off, int64_t dim[4], int64_t stride[4]) {
    const TensorObj* t = T(v);
    dtype = (int)t->t;
    off = t->off;
    for (size_t i = 0; i < t->d.size() && i < 4; i++) { dim[i] = t->d[i]; stride[i] = t->s[i]; }
    return (int)t->d.size();
}
void* tensorHost(const Value& v) {
    const TensorObj* t = T(v);
    static char none[8];
    return t->dev >= 0 ? nullptr : t->host->empty() ? none : t->at(t->off);
}
bool tensorContiguous(const Value& v, int64_t& n) { n = T(v)->size(); return contiguous(T(v)); }
std::string tensorTypeName(const Value& v) {
    std::string s = std::string("tensor<") + kDtName[(int)T(v)->t];
    for (int64_t x : T(v)->d) s += ", " + std::to_string(x);
    return s + ">";
}

void installTensor(Interp& I, const EnvRef& builtins) {
    g_cls = nativeClass(I, "tensor", tCtor, {
        {"to", mTo}, {"copy", mCopy}, {"astype", mAstype}, {"reshape", mReshape}, {"flatten", mFlatten}, {"transpose", mTranspose}, {"squeeze", mSqueeze},
        {"unsqueeze", mUnsqueeze}, {"to_list", mToList}, {"to_matrix", mToMatrix}, {"item", mItem}, {"fill", mFill}, {"buffer", mBuffer}, {"clip", mClip}, {"dot", mDot},
        {"sum", mReduce<RSum>}, {"prod", mReduce<RProd>}, {"min", mReduce<RMin>}, {"max", mReduce<RMax>}, {"argmin", mReduce<RArgMin>}, {"argmax", mReduce<RArgMax>},
        {"mean", mMean}, {"var", mVar}, {"std", mStd}, {"any", mAny}, {"all", mAll},
        {"abs", mUnary<Abs>}, {"sign", mUnary<Sign>}, {"floor", mUnary<Floor>}, {"ceil", mUnary<Ceil>}, {"round", mUnary<Round>}, {"sqrt", mUnary<Sqrt>},
        {"exp", mUnary<Exp>}, {"log", mUnary<Log>}, {"log2", mUnary<Log2>}, {"log10", mUnary<Log10>}, {"sin", mUnary<Sin>}, {"cos", mUnary<Cos>}, {"tan", mUnary<Tan>},
        {"asin", mUnary<Asin>}, {"acos", mUnary<Acos>}, {"atan", mUnary<Atan>}, {"sinh", mUnary<Sinh>}, {"cosh", mUnary<Cosh>}, {"tanh", mUnary<Tanh>},
        {"__len__", mLen}, {"__getitem__", tGet}, {"__setitem__", tSet}, {"__iter__", mIter}, {"__bool__", mBool}, {"__abs__", mUnary<Abs>}, {"__float__", mFloat}, {"__int__", mInt},
        {"__repr__", mRepr}, {"__str__", mRepr}});
    g_ref = refOf(I, g_cls);
    const std::pair<const char*, NativeFn> fns[] = {
        {"zeros", tZeros}, {"ones", tOnes}, {"empty", tEmpty}, {"full", tFull}, {"rand", tRand}, {"randn", tRandn}, {"arange", tArange}, {"linspace", tLinspace}, {"eye", tEye},
        {"from_list", tCtor}, {"from_buffer", tFromBuffer}, {"seed", tSeed}, {"where", tWhere}, {"maximum", tPair<Max>}, {"minimum", tPair<Min>}, {"concat", tConcat},
        {"stack", tStack}, {"allclose", tAllclose}};
    for (auto& f : fns) g_cls->attrs[intern(f.first)] = mkBuiltin((std::string("tensor.") + f.first).c_str(), f.second);
    const std::pair<const char*, NativeFn> props[] = {{"shape", gShape}, {"ndim", gNdim}, {"size", gSize}, {"dtype", gDtype}, {"device", gDevice}, {"T", gT}, {"len", mLen}};
    for (auto& p : props) {
        auto o = makeObj<PropertyObj>();
        o->getter = mkBuiltin(p.first, p.second);
        g_cls->attrs[intern(p.first)] = Value::obj(o);
    }
    builtins->define(intern("tensor"), Value::obj(g_ref));
}

} // namespace ax
