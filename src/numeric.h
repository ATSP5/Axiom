// Axiom — pomocnicze funkcje modułów numerycznych (numeric.cpp, numeric2.cpp).
#pragma once
#include "native.h"
#include <cmath>
#include <complex>

namespace ax::num {

using M = MatrixObj;
using C = std::complex<double>;

inline M* mp(const Value& v) { return static_cast<M*>(v.o.get()); }
inline bool isM(const Value& v) { return isKind(v, Kind::Matrix); }
inline double& at(M* m, int64_t i, int64_t j) { return m->d[(size_t)(i * m->c + j)]; }

// dowolna wartość -> nowa macierz (kopia): przez wbudowane mat()
// Macierz zespolona jest odrzucana: funkcje numeryczne czytają tylko części rzeczywiste.
inline Value toMat(Interp& I, const Value& v, const char* fn = nullptr) {
    static int id = intern("mat");
    Value m = I.call1(I.builtins->find(id)->v, v);
    if (matrixIsComplex(m))
        I.raise("TypeError", std::string(fn ? fn : "funkcja numeryczna") + "(): macierze zespolone nie są obsługiwane (użyj real(A), imag(A) albo abs(A))");
    return m;
}
inline Value newMat(int64_t r, int64_t c) { return mkMatrix(r, c, 0.0); }

// wartość -> wektor liczb (macierz spłaszczona wierszami)
inline std::vector<double> vecOf(Interp& I, const Value& v) {
    if (v.isNum()) return {v.num()};
    if (isM(v) && mp(v)->im.empty()) return mp(v)->d;
    Value m = toMat(I, v);   // zgłasza błąd dla macierzy zespolonej
    return mp(m)->d;
}
inline Value rowV(const std::vector<double>& x) {
    Value m = newMat(1, (int64_t)x.size());
    mp(m)->d = x;
    return m;
}
inline Value colV(const std::vector<double>& x) {
    Value m = newMat((int64_t)x.size(), 1);
    mp(m)->d = x;
    return m;
}
// wynik o kształcie wektora wejściowego (kolumna zostaje kolumną)
inline Value likeV(const Value& src, const std::vector<double>& x) {
    if (isM(src) && mp(src)->c == 1 && mp(src)->r > 1) return colV(x);
    return rowV(x);
}
inline Value squareArg(Interp& I, const Args& a, size_t i, const char* fn) {
    if (a.pos.size() <= i) I.raise("TypeError", std::string(fn) + "(): brak argumentu");
    Value m = toMat(I, a.pos[i], fn);
    if (mp(m)->r != mp(m)->c) I.raise("ValueError", std::string(fn) + "(): macierz musi być kwadratowa");
    return m;
}
inline Value matArg(Interp& I, const Args& a, size_t i, const char* fn) {
    if (a.pos.size() <= i) I.raise("TypeError", std::string(fn) + "(): brak argumentu " + std::to_string(i + 1));
    return toMat(I, a.pos[i], fn);
}
inline Value mmul(const Value& a, const Value& b) {
    M *x = mp(a), *y = mp(b);
    Value o = newMat(x->r, y->c);
    M* z = mp(o);
    for (int64_t i = 0; i < x->r; i++)
        for (int64_t k = 0; k < x->c; k++) {
            double v = x->d[(size_t)(i * x->c + k)];
            if (v == 0) continue;
            for (int64_t j = 0; j < y->c; j++) z->d[(size_t)(i * z->c + j)] += v * y->d[(size_t)(k * y->c + j)];
        }
    return o;
}
inline Value mT(const Value& a) {
    M* x = mp(a);
    Value o = newMat(x->c, x->r);
    for (int64_t i = 0; i < x->r; i++) for (int64_t j = 0; j < x->c; j++) at(mp(o), j, i) = at(x, i, j);
    return o;
}
inline Value identity(int64_t n) {
    Value o = newMat(n, n);
    for (int64_t i = 0; i < n; i++) at(mp(o), i, i) = 1;
    return o;
}
// lista liczb zespolonych
inline Value complexList(const std::vector<C>& x) {
    std::vector<Value> out;
    out.reserve(x.size());
    for (auto& c : x) out.push_back(mkComplex(c.real(), c.imag()));
    return mkList(out);
}
inline bool complexSeq(Interp& I, const Value& v, std::vector<C>& out) {
    if (isM(v)) { M* m = mp(v); for (size_t k = 0; k < m->d.size(); k++) out.emplace_back(m->d[k], m->im.empty() ? 0.0 : m->im[k]); return true; }
    if (!isKind(v, Kind::List) && !isKind(v, Kind::Tuple)) return false;
    for (auto& x : I.toVector(v)) {
        if (x.isNum()) out.emplace_back(x.num(), 0);
        else if (isKind(x, Kind::Complex)) out.emplace_back(as<ComplexObj>(x)->re, as<ComplexObj>(x)->im);
        else return false;
    }
    return true;
}
// wywołanie funkcji użytkownika f(x) -> liczba
inline double callNum(Interp& I, const Value& f, double x, const char* what) {
    Value r = I.call1(f, Value::flt(x));
    if (isM(r) && mp(r)->d.size() == 1) return mp(r)->d[0];
    if (!r.isNum()) I.raise("TypeError", std::string(what) + ": funkcja powinna zwrócić liczbę, nie '" + I.typeName(r) + "'");
    return r.num();
}

} // namespace ax::num
