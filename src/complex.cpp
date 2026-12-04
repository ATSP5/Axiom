// Axiom — liczby zespolone: typ complex, literał 3 + 4i (lub 4j), arytmetyka, funkcje
// real / imag / conj / angle / abs, math.sqrt(-1) == 1i.
#include "interp.h"
#include <cmath>
#include <complex>
#include <cstdlib>

namespace ax {

using C = std::complex<double>;

Value mkComplex(double re, double im) { return Value::obj(std::make_shared<ComplexObj>(re, im)); }
static Value mkC(const C& z) { return mkComplex(z.real(), z.imag()); }

bool isComplex(const Value& v) { return isKind(v, Kind::Complex); }

static C toC(const Value& v) {
    if (isKind(v, Kind::Complex)) { auto* c = as<ComplexObj>(v); return C(c->re, c->im); }
    return C(v.num(), 0.0);
}

std::string complexRepr(double re, double im) {
    auto part = [](double d) {
        std::string s = fmtFloat(d);
        if (s.size() > 2 && s.compare(s.size() - 2, 2, ".0") == 0) s.resize(s.size() - 2);   // 3.0 -> 3
        return s;
    };
    if (re == 0.0 && !std::signbit(re)) return part(im) + "i";
    std::string s = "(" + part(re);
    if (im >= 0 || std::isnan(im)) s += "+";
    return s + part(im) + "i)";
}

// Operator dwuargumentowy, gdy co najmniej jeden argument jest zespolony.
bool complexBinop(Interp& I, int op, const Value& a, const Value& b, Value& out) {
    if (!(isComplex(a) || a.isNum()) || !(isComplex(b) || b.isNum())) return false;
    C x = toC(a), y = toC(b);
    switch (op) {
        case OP_ADD: out = mkC(x + y); return true;
        case OP_SUB: out = mkC(x - y); return true;
        case OP_MUL: out = mkC(x * y); return true;
        case OP_DIV:
            if (y == C(0, 0)) I.raise("ZeroDivisionError", "dzielenie liczby zespolonej przez zero");
            out = mkC(x / y); return true;
        case OP_POW:
            if (x == C(0, 0)) {
                if (y == C(0, 0)) { out = mkComplex(1, 0); return true; }
                if (y.real() < 0 || y.imag() != 0) I.raise("ZeroDivisionError", "0 do potęgi ujemnej lub zespolonej");
                out = mkComplex(0, 0); return true;
            }
            if (b.isInt() && std::llabs(b.i) <= 64) {      // dokładne potęgi całkowite: (1i)^2 == -1
                C r(1, 0), base = x;
                int64_t e = std::llabs(b.i);
                while (e > 0) { if (e & 1) r *= base; base *= base; e >>= 1; }
                out = mkC(b.i < 0 ? C(1, 0) / r : r);
                return true;
            }
            out = mkC(std::pow(x, y)); return true;
        case OP_EQ: out = Value::boolean(x == y); return true;
        case OP_NE: out = Value::boolean(x != y); return true;
        case OP_FLOORDIV: case OP_MOD:
            I.raise("TypeError", "operacja '" + std::string(opName(op)) + "' nie jest określona dla liczb zespolonych");
        case OP_LT: case OP_LE: case OP_GT: case OP_GE:
            I.raise("TypeError", "liczb zespolonych nie można porównywać operatorem '" + std::string(opName(op)) + "' (porównaj abs(z))");
        default: return false;
    }
}

Value complexUnop(Interp& I, int op, const Value& a) {
    auto* c = as<ComplexObj>(a);
    if (op == OP_NEG) return mkComplex(-c->re, -c->im);
    if (op == OP_POS) return a;
    I.raise("TypeError", "operator '~' nie jest określony dla liczb zespolonych");
}

// ---------------------------------------------------------------- funkcje
static Value ctorComplex(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 2, "complex");
    if (a.pos.size() == 2 && (isKind(a.pos[0], Kind::Matrix) || isKind(a.pos[1], Kind::Matrix))) return matrixComplex(I, a.pos[0], a.pos[1]);
    if (a.pos.size() == 1 && isKind(a.pos[0], Kind::Matrix)) return a.pos[0];
    double re = 0, im = 0;
    if (a.pos.size() >= 1) {
        if (isComplex(a.pos[0])) { auto* c = as<ComplexObj>(a.pos[0]); re = c->re; im = c->im; }
        else if (isKind(a.pos[0], Kind::Str)) {
            std::string s = as<StrObj>(a.pos[0])->s, t;
            for (char ch : s) if (ch != ' ' && ch != '(' && ch != ')') t += ch;
            char* end = nullptr;
            const char* p = t.c_str();
            double first = std::strtod(p, &end);
            if (end == p) {
                if (*p == 'i' || *p == 'j' || ((*p == '+' || *p == '-') && (p[1] == 'i' || p[1] == 'j'))) {
                    im = *p == '-' ? -1 : 1;
                    end = (char*)p + ((*p == '+' || *p == '-') ? 2 : 1);
                } else I.raise("ValueError", "complex(): niepoprawny tekst '" + s + "'");
            } else if (*end == 'i' || *end == 'j') { im = first; end++; }
            else {
                re = first;
                if (*end == '+' || *end == '-') {
                    const char* q = end;
                    double second = std::strtod(q, &end);
                    if (end == q) { second = *q == '-' ? -1 : 1; end = (char*)q + 1; }
                    if (*end != 'i' && *end != 'j') I.raise("ValueError", "complex(): niepoprawny tekst '" + s + "'");
                    im = second; end++;
                }
            }
            if (*end) I.raise("ValueError", "complex(): niepoprawny tekst '" + s + "'");
        } else re = argNum(I, a, 0, "complex");
    }
    if (a.pos.size() == 2) {
        if (isComplex(a.pos[1])) { auto* c = as<ComplexObj>(a.pos[1]); re -= c->im; im += c->re; }
        else im += argNum(I, a, 1, "complex");
    }
    return mkComplex(re, im);
}

static C argC(Interp& I, const Args& a, size_t i, const char* fn) {
    const Value& v = a.pos.at(i);
    if (isComplex(v) || v.isNum()) return toC(v);
    I.raise("TypeError", std::string(fn) + "(): argument musi być liczbą, nie '" + I.typeName(v) + "'");
}

static Value fnReal(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "real");
    if (isKind(a.pos[0], Kind::Matrix)) return matrixPart(I, a.pos[0], 'r');
    if (!isComplex(a.pos[0])) { argNum(I, a, 0, "real"); return a.pos[0].isBool() ? Value::integer(a.pos[0].b) : a.pos[0]; }
    return Value::flt(argC(I, a, 0, "real").real());
}
static Value fnImag(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "imag");
    if (isKind(a.pos[0], Kind::Matrix)) return matrixPart(I, a.pos[0], 'i');
    C z = argC(I, a, 0, "imag");
    if (!isComplex(a.pos[0])) return a.pos[0].isFloat() ? Value::flt(0.0) : Value::integer(0);
    return Value::flt(z.imag());
}
static Value fnConj(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "conj");
    if (isKind(a.pos[0], Kind::Matrix)) return matrixPart(I, a.pos[0], 'c');
    if (!isComplex(a.pos[0])) { argNum(I, a, 0, "conj"); return a.pos[0]; }
    return mkC(std::conj(argC(I, a, 0, "conj")));
}
static Value fnAngle(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "angle");
    if (isKind(a.pos[0], Kind::Matrix)) return matrixPart(I, a.pos[0], 'g');
    return Value::flt(std::arg(argC(I, a, 0, "angle")));
}
static Value methConj(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "conj");
    auto* c = as<ComplexObj>(self);
    return mkComplex(c->re, -c->im);
}

double complexAbs(const Value& v) { auto* c = as<ComplexObj>(v); return std::hypot(c->re, c->im); }

bool complexAttr(Interp& I, const Value& v, int name, Value& out) {
    static int re = intern("real"), im = intern("imag"), cj = intern("conj");
    auto* c = as<ComplexObj>(v);
    if (name == re) { out = Value::flt(c->re); return true; }
    if (name == im) { out = Value::flt(c->im); return true; }
    if (name == cj) {
        auto b = std::make_shared<BuiltinObj>("conj", methConj);
        out = Value::obj(std::make_shared<BoundMethodObj>(v, Value::obj(b)));
        return true;
    }
    (void)I;
    return false;
}

// math.sqrt / exp / log / sin ... dla argumentów zespolonych (sqrt i log liczby ujemnej też dają complex)
bool complexMath(Interp& I, const std::string& n, const Value& x, Value& out) {
    bool cplx = isComplex(x);
    if (!cplx) {
        if (!x.isNum()) return false;
        double d = x.num();
        if (!((n == "sqrt" || n == "log" || n == "log10" || n == "log2") && d < 0)) return false;
    }
    C z = toC(x), r;
    if (n == "sqrt") {
        if (!cplx) { out = mkComplex(0, std::sqrt(-x.num())); return true; }   // sqrt(-1) == 1i (dokładnie)
        r = std::sqrt(z);
    }
    else if (n == "exp") r = std::exp(z);
    else if (n == "log") r = std::log(z);
    else if (n == "log10") r = std::log10(z);
    else if (n == "log2") r = std::log(z) / std::log(2.0);
    else if (n == "sin") r = std::sin(z); else if (n == "cos") r = std::cos(z); else if (n == "tan") r = std::tan(z);
    else if (n == "sinh") r = std::sinh(z); else if (n == "cosh") r = std::cosh(z); else if (n == "tanh") r = std::tanh(z);
    else if (n == "asin") r = std::asin(z); else if (n == "acos") r = std::acos(z); else if (n == "atan") r = std::atan(z);
    else if (n == "fabs") { out = Value::flt(std::abs(z)); return true; }
    else I.raise("TypeError", "math." + n + "() nie obsługuje liczb zespolonych");
    out = mkC(r);
    return true;
}

void installComplex(Interp& I, const EnvRef& builtins) {
    auto def = [&](const char* n, NativeFn f) { builtins->define(intern(n), mkBuiltin(n, f)); };
    def("real", fnReal);
    def("imag", fnImag);
    def("conj", fnConj);
    def("angle", fnAngle);
    ClassObj* c = I.cls("complex");
    c->ctor = ctorComplex;
}

} // namespace ax
