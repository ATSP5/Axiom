// Axiom — obliczenia numeryczne (cz. 1): kształt macierzy, rozkłady (LU, QR, Cholesky, SVD), wartości własne
// macierzy ogólnych, pinv / cond / expm / sqrtm / logm, wielomiany, FFT i filtry, pliki .npy i tekstowe.
#include "numeric.h"
#include "tools.h"
#include <algorithm>
#include <cstring>
#include <numeric>

namespace ax {

using namespace nat;
using namespace num;

namespace {

const double kPi = 3.14159265358979323846;

int64_t axisArg(Interp& I, const Args& a, size_t pos, M* m) {
    Value v = argOrKw(a, pos, "axis");
    if (v.isNone()) return (m->r == 1) ? 1 : 0;   // wektor wierszowy: wzdłuż wektora; macierz: po kolumnach (jak MATLAB)
    if (!v.isInt() || (v.i != 0 && v.i != 1)) I.raise("ValueError", "axis musi być 0 (wzdłuż kolumn) albo 1 (wzdłuż wierszy)");
    return v.i;
}

// ---------------------------------------------------------------- kształt
Value fCumprod(Interp& I, Value self, Args& a) {
    Value m = toMat(I, self.isNone() ? a.pos.at(0) : self);
    M* x = mp(m);
    int64_t ax = axisArg(I, a, self.isNone() ? 1 : 0, x);
    if (ax == 0) { for (int64_t i = 1; i < x->r; i++) for (int64_t j = 0; j < x->c; j++) at(x, i, j) *= at(x, i - 1, j); }
    else { for (int64_t i = 0; i < x->r; i++) for (int64_t j = 1; j < x->c; j++) at(x, i, j) *= at(x, i, j - 1); }
    return m;
}
Value fFliplr(Interp& I, Value self, Args& a) {
    Value m = toMat(I, self.isNone() ? a.pos.at(0) : self);
    M* x = mp(m);
    for (int64_t i = 0; i < x->r; i++) std::reverse(x->d.begin() + i * x->c, x->d.begin() + (i + 1) * x->c);
    return m;
}
Value fFlipud(Interp& I, Value self, Args& a) {
    Value m = toMat(I, self.isNone() ? a.pos.at(0) : self);
    M* x = mp(m);
    for (int64_t i = 0; i < x->r / 2; i++) for (int64_t j = 0; j < x->c; j++) std::swap(at(x, i, j), at(x, x->r - 1 - i, j));
    return m;
}
Value fFlip(Interp& I, Value self, Args& a) {
    Value src = self.isNone() ? a.pos.at(0) : self;
    Value m = toMat(I, src);
    return mp(m)->r == 1 ? fFliplr(I, m, a) : fFlipud(I, m, a);
}
Value rot90once(const Value& m) {   // obrót o 90 stopni przeciwnie do ruchu wskazówek zegara
    M* x = mp(m);
    Value o = newMat(x->c, x->r);
    for (int64_t i = 0; i < x->r; i++) for (int64_t j = 0; j < x->c; j++) at(mp(o), x->c - 1 - j, i) = at(x, i, j);
    return o;
}
Value fRot90(Interp& I, Value self, Args& a) {
    size_t off = self.isNone() ? 1 : 0;
    Value m = toMat(I, self.isNone() ? a.pos.at(0) : self);
    Value kv = argOrKw(a, off, "k", Value::integer(1));
    int64_t k = ((kv.isInt() ? kv.i : (int64_t)kv.num()) % 4 + 4) % 4;
    for (int64_t i = 0; i < k; i++) m = rot90once(m);
    return m;
}
Value fCircshift(Interp& I, Value self, Args& a) {
    size_t off = self.isNone() ? 1 : 0;
    Value m = toMat(I, self.isNone() ? a.pos.at(0) : self);
    M* x = mp(m);
    if (a.pos.size() <= off) I.raise("TypeError", "circshift(A, k): brak przesunięcia");
    int64_t k = argInt(I, a, off, "circshift");
    int64_t ax = axisArg(I, a, off + 1, x);
    Value o = newMat(x->r, x->c);
    for (int64_t i = 0; i < x->r; i++)
        for (int64_t j = 0; j < x->c; j++) {
            int64_t ni = i, nj = j;
            if (ax == 0) ni = ((i + k) % x->r + x->r) % x->r; else nj = ((j + k) % x->c + x->c) % x->c;
            at(mp(o), ni, nj) = at(x, i, j);
        }
    return o;
}
Value fSqueeze(Interp& I, Value self, Args& a) { return toMat(I, self.isNone() ? a.pos.at(0) : self); }
Value fTriu(Interp& I, Value self, Args& a) {
    size_t off = self.isNone() ? 1 : 0;
    Value m = toMat(I, self.isNone() ? a.pos.at(0) : self);
    int64_t k = a.pos.size() > off ? argInt(I, a, off, "triu") : 0;
    M* x = mp(m);
    for (int64_t i = 0; i < x->r; i++) for (int64_t j = 0; j < x->c; j++) if (j - i < k) at(x, i, j) = 0;
    return m;
}
Value fTril(Interp& I, Value self, Args& a) {
    size_t off = self.isNone() ? 1 : 0;
    Value m = toMat(I, self.isNone() ? a.pos.at(0) : self);
    int64_t k = a.pos.size() > off ? argInt(I, a, off, "tril") : 0;
    M* x = mp(m);
    for (int64_t i = 0; i < x->r; i++) for (int64_t j = 0; j < x->c; j++) if (j - i > k) at(x, i, j) = 0;
    return m;
}
Value fDiff(Interp& I, Value self, Args& a) {
    size_t off = self.isNone() ? 1 : 0;
    Value src = self.isNone() ? a.pos.at(0) : self;
    std::vector<double> x = vecOf(I, src);
    int64_t n = a.pos.size() > off ? argInt(I, a, off, "diff") : 1;
    for (int64_t k = 0; k < n && !x.empty(); k++) {
        for (size_t i = 0; i + 1 < x.size(); i++) x[i] = x[i + 1] - x[i];
        x.pop_back();
    }
    return likeV(src, x);
}
Value fUnique(Interp& I, Value self, Args& a) {
    std::vector<double> x = vecOf(I, self.isNone() ? a.pos.at(0) : self);
    std::sort(x.begin(), x.end());
    x.erase(std::unique(x.begin(), x.end()), x.end());
    return rowV(x);
}
Value fDot(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "dot");
    auto x = vecOf(I, a.pos[0]), y = vecOf(I, a.pos[1]);
    if (x.size() != y.size()) I.raise("ValueError", "dot(): wektory mają różne długości");
    double s = 0;
    for (size_t i = 0; i < x.size(); i++) s += x[i] * y[i];
    return Value::flt(s);
}
Value fCross(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "cross");
    auto x = vecOf(I, a.pos[0]), y = vecOf(I, a.pos[1]);
    if (x.size() != 3 || y.size() != 3) I.raise("ValueError", "cross(): wektory muszą mieć 3 elementy");
    return likeV(a.pos[0], {x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]});
}
Value fCumtrapz(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "cumtrapz");
    std::vector<double> x, y;
    if (a.pos.size() == 2) { x = vecOf(I, a.pos[0]); y = vecOf(I, a.pos[1]); }
    else { y = vecOf(I, a.pos[0]); x.resize(y.size()); std::iota(x.begin(), x.end(), 0.0); }
    if (x.size() != y.size()) I.raise("ValueError", "cumtrapz(): x i y mają różne długości");
    std::vector<double> o(y.size(), 0.0);
    for (size_t i = 1; i < y.size(); i++) o[i] = o[i - 1] + 0.5 * (x[i] - x[i - 1]) * (y[i] + y[i - 1]);
    return likeV(a.pos.back(), o);
}
Value fGradient(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "gradient");
    std::vector<double> y = vecOf(I, a.pos[0]);
    double h = a.pos.size() > 1 ? argNum(I, a, 1, "gradient") : 1.0;
    size_t n = y.size();
    std::vector<double> g(n, 0.0);
    if (n >= 2) {
        g[0] = (y[1] - y[0]) / h;
        g[n - 1] = (y[n - 1] - y[n - 2]) / h;
        for (size_t i = 1; i + 1 < n; i++) g[i] = (y[i + 1] - y[i - 1]) / (2 * h);
    }
    return likeV(a.pos[0], g);
}

// ---------------------------------------------------------------- rozkłady
// lu(A) -> (L, U, P),  P * A == L * U
Value fLu(Interp& I, Value, Args& a) {
    Value um = squareArg(I, a, 0, "lu");
    M* u = mp(um);
    int64_t n = u->r;
    Value lm = identity(n), pm = identity(n);
    M *l = mp(lm), *p = mp(pm);
    for (int64_t k = 0; k < n; k++) {
        int64_t piv = k;
        for (int64_t i = k + 1; i < n; i++) if (std::fabs(at(u, i, k)) > std::fabs(at(u, piv, k))) piv = i;
        if (piv != k) {
            for (int64_t j = 0; j < n; j++) { std::swap(at(u, k, j), at(u, piv, j)); std::swap(at(p, k, j), at(p, piv, j)); }
            for (int64_t j = 0; j < k; j++) std::swap(at(l, k, j), at(l, piv, j));
        }
        if (at(u, k, k) == 0) continue;
        for (int64_t i = k + 1; i < n; i++) {
            double f = at(u, i, k) / at(u, k, k);
            at(l, i, k) = f;
            at(u, i, k) = 0;
            for (int64_t j = k + 1; j < n; j++) at(u, i, j) -= f * at(u, k, j);
        }
    }
    return mkTuple({lm, um, pm});
}

// qr(A) -> (Q, R) metodą Householdera; A: m x n, Q: m x m, R: m x n
void householderQR(const Value& am, Value& qm, Value& rm) {
    M* src = mp(am);
    int64_t m = src->r, n = src->c;
    rm = newMat(m, n);
    mp(rm)->d = src->d;
    qm = identity(m);
    M *r = mp(rm), *q = mp(qm);
    std::vector<double> v((size_t)m);
    for (int64_t k = 0; k < std::min(m - 1, n); k++) {
        double norm = 0;
        for (int64_t i = k; i < m; i++) norm += at(r, i, k) * at(r, i, k);
        norm = std::sqrt(norm);
        if (norm == 0) continue;
        double alpha = at(r, k, k) > 0 ? -norm : norm;
        double vn = 0;
        for (int64_t i = k; i < m; i++) { v[(size_t)i] = at(r, i, k) - (i == k ? alpha : 0); vn += v[(size_t)i] * v[(size_t)i]; }
        if (vn == 0) continue;
        for (int64_t j = 0; j < n; j++) {
            double s = 0;
            for (int64_t i = k; i < m; i++) s += v[(size_t)i] * at(r, i, j);
            s = 2 * s / vn;
            for (int64_t i = k; i < m; i++) at(r, i, j) -= s * v[(size_t)i];
        }
        for (int64_t i = 0; i < m; i++) {
            double s = 0;
            for (int64_t j = k; j < m; j++) s += at(q, i, j) * v[(size_t)j];
            s = 2 * s / vn;
            for (int64_t j = k; j < m; j++) at(q, i, j) -= s * v[(size_t)j];
        }
    }
    for (int64_t i = 0; i < m; i++) for (int64_t j = 0; j < std::min(i, n); j++) at(r, i, j) = 0;
}
Value fQr(Interp& I, Value, Args& a) {
    Value am = matArg(I, a, 0, "qr"), q, r;
    householderQR(am, q, r);
    return mkTuple({q, r});
}

// chol(A) -> R górnotrójkątna (R' * R == A); chol(A, lower = true) -> L
Value fChol(Interp& I, Value, Args& a) {
    Value am = squareArg(I, a, 0, "chol");
    M* x = mp(am);
    int64_t n = x->r;
    Value lm = newMat(n, n);
    M* l = mp(lm);
    for (int64_t j = 0; j < n; j++) {
        double s = at(x, j, j);
        for (int64_t k = 0; k < j; k++) s -= at(l, j, k) * at(l, j, k);
        if (s <= 0) I.raise("ValueError", "chol(): macierz nie jest dodatnio określona");
        at(l, j, j) = std::sqrt(s);
        for (int64_t i = j + 1; i < n; i++) {
            double t = at(x, i, j);
            for (int64_t k = 0; k < j; k++) t -= at(l, i, k) * at(l, j, k);
            at(l, i, j) = t / at(l, j, j);
        }
    }
    return I.truthy(kw(a, "lower", Value::boolean(false))) ? lm : mT(lm);
}

// SVD jednostronną metodą Jacobiego: A = U * diag(s) * V'
void svdJacobi(const Value& am, Value& um, std::vector<double>& s, Value& vm) {
    M* src = mp(am);
    bool flip = src->r < src->c;
    Value w = flip ? mT(am) : am;
    M* x = mp(w);
    int64_t m = x->r, n = x->c;
    um = newMat(m, n);
    mp(um)->d = x->d;
    vm = identity(n);
    M *u = mp(um), *v = mp(vm);
    for (int sweep = 0; sweep < 60; sweep++) {
        double off = 0;
        for (int64_t p = 0; p < n - 1; p++)
            for (int64_t q = p + 1; q < n; q++) {
                double alpha = 0, beta = 0, gamma = 0;
                for (int64_t i = 0; i < m; i++) {
                    alpha += at(u, i, p) * at(u, i, p);
                    beta += at(u, i, q) * at(u, i, q);
                    gamma += at(u, i, p) * at(u, i, q);
                }
                if (gamma == 0 || std::fabs(gamma) <= 1e-15 * std::sqrt(alpha * beta)) continue;
                off = std::max(off, std::fabs(gamma) / std::sqrt(alpha * beta));
                double zeta = (beta - alpha) / (2 * gamma);
                double t = (zeta >= 0 ? 1.0 : -1.0) / (std::fabs(zeta) + std::sqrt(1 + zeta * zeta));
                double c = 1 / std::sqrt(1 + t * t), sn = c * t;
                for (int64_t i = 0; i < m; i++) {
                    double up = at(u, i, p), uq = at(u, i, q);
                    at(u, i, p) = c * up - sn * uq;
                    at(u, i, q) = sn * up + c * uq;
                }
                for (int64_t i = 0; i < n; i++) {
                    double vp = at(v, i, p), vq = at(v, i, q);
                    at(v, i, p) = c * vp - sn * vq;
                    at(v, i, q) = sn * vp + c * vq;
                }
            }
        if (off < 1e-14) break;
    }
    s.assign((size_t)n, 0.0);
    for (int64_t j = 0; j < n; j++) {
        double nr = 0;
        for (int64_t i = 0; i < m; i++) nr += at(u, i, j) * at(u, i, j);
        nr = std::sqrt(nr);
        s[(size_t)j] = nr;
        if (nr > 0) for (int64_t i = 0; i < m; i++) at(u, i, j) /= nr;
    }
    // sortowanie malejąco
    std::vector<int64_t> idx((size_t)n);
    std::iota(idx.begin(), idx.end(), 0);
    std::stable_sort(idx.begin(), idx.end(), [&](int64_t i, int64_t j) { return s[(size_t)i] > s[(size_t)j]; });
    Value u2 = newMat(m, n), v2 = newMat(n, n);
    std::vector<double> s2((size_t)n);
    for (int64_t j = 0; j < n; j++) {
        int64_t k = idx[(size_t)j];
        s2[(size_t)j] = s[(size_t)k];
        for (int64_t i = 0; i < m; i++) at(mp(u2), i, j) = at(u, i, k);
        for (int64_t i = 0; i < n; i++) at(mp(v2), i, j) = at(v, i, k);
    }
    s = s2;
    if (flip) { um = v2; vm = u2; } else { um = u2; vm = v2; }
}
Value fSvd(Interp& I, Value, Args& a) {
    Value am = matArg(I, a, 0, "svd"), u, v;
    std::vector<double> s;
    svdJacobi(am, u, s, v);
    return mkTuple({u, rowV(s), v});
}
Value fSvdvals(Interp& I, Value, Args& a) {
    Value am = matArg(I, a, 0, "svdvals"), u, v;
    std::vector<double> s;
    svdJacobi(am, u, s, v);
    return rowV(s);
}
double svdTol(const Value& am, const std::vector<double>& s) {
    return std::max(mp(am)->r, mp(am)->c) * (s.empty() ? 0 : s[0]) * 2.220446049250313e-16;
}
Value fPinv(Interp& I, Value, Args& a) {
    Value am = matArg(I, a, 0, "pinv"), u, v;
    std::vector<double> s;
    svdJacobi(am, u, s, v);
    double tol = a.pos.size() > 1 ? argNum(I, a, 1, "pinv") : svdTol(am, s);
    M *U = mp(u), *V = mp(v);
    Value o = newMat(mp(am)->c, mp(am)->r);
    for (size_t k = 0; k < s.size(); k++) {
        if (s[k] <= tol) continue;
        for (int64_t i = 0; i < V->r; i++)
            for (int64_t j = 0; j < U->r; j++) at(mp(o), i, j) += at(V, i, (int64_t)k) * at(U, j, (int64_t)k) / s[k];
    }
    return o;
}
Value fCond(Interp& I, Value, Args& a) {
    Value am = matArg(I, a, 0, "cond"), u, v;
    std::vector<double> s;
    svdJacobi(am, u, s, v);
    if (s.empty()) return Value::flt(0);
    return Value::flt(s.back() == 0 ? INFINITY : s[0] / s.back());
}
Value fNull(Interp& I, Value, Args& a) {
    Value am = matArg(I, a, 0, "null");
    M* x = mp(am);
    // pełne V: SVD macierzy A' * A (n x n)
    Value u, v;
    std::vector<double> s;
    svdJacobi(mmul(mT(am), am), u, s, v);
    double tol = 0;
    for (double d : s) tol = std::max(tol, d);
    tol = tol * std::max(x->r, x->c) * 2.220446049250313e-16 * 16;
    std::vector<int64_t> cols;
    for (size_t k = 0; k < s.size(); k++) if (s[k] <= tol) cols.push_back((int64_t)k);
    Value o = newMat(x->c, (int64_t)cols.size());
    for (size_t k = 0; k < cols.size(); k++) for (int64_t i = 0; i < x->c; i++) at(mp(o), i, (int64_t)k) = at(mp(v), i, cols[k]);
    return o;
}
Value fOrth(Interp& I, Value, Args& a) {
    Value am = matArg(I, a, 0, "orth"), u, v;
    std::vector<double> s;
    svdJacobi(am, u, s, v);
    double tol = svdTol(am, s);
    int64_t rank = 0;
    for (double d : s) if (d > tol) rank++;
    Value o = newMat(mp(u)->r, rank);
    for (int64_t j = 0; j < rank; j++) for (int64_t i = 0; i < mp(u)->r; i++) at(mp(o), i, j) = at(mp(u), i, j);
    return o;
}

// ---------------------------------------------------------------- wartości własne macierzy ogólnej (Hessenberg + QR)
bool hqr(std::vector<std::vector<double>>& a, std::vector<C>& w) {
    int n = (int)a.size();
    w.assign((size_t)n, C(0, 0));
    // redukcja do postaci Hessenberga (eliminacja z wyborem elementu głównego)
    for (int m = 1; m < n - 1; m++) {
        double x = 0;
        int i = m;
        for (int j = m; j < n; j++) if (std::fabs(a[j][m - 1]) > std::fabs(x)) { x = a[j][m - 1]; i = j; }
        if (i != m) {
            for (int j = m - 1; j < n; j++) std::swap(a[i][j], a[m][j]);
            for (int j = 0; j < n; j++) std::swap(a[j][i], a[j][m]);
        }
        if (x != 0) {
            for (i = m + 1; i < n; i++) {
                double y = a[i][m - 1];
                if (y == 0) continue;
                y /= x;
                a[i][m - 1] = y;
                for (int j = m; j < n; j++) a[i][j] -= y * a[m][j];
                for (int j = 0; j < n; j++) a[j][m] += y * a[j][i];
            }
        }
    }
    for (int i = 2; i < n; i++) for (int j = 0; j < i - 1; j++) a[i][j] = 0;
    auto sign = [](double x, double y) { return y >= 0 ? std::fabs(x) : -std::fabs(x); };
    int nn = n - 1, l, m, its;
    double z = 0, y, x, ww, v, u, t = 0, s, r = 0, q = 0, p = 0, anorm = 0;
    for (int i = 0; i < n; i++) for (int j = std::max(i - 1, 0); j < n; j++) anorm += std::fabs(a[i][j]);
    while (nn >= 0) {
        its = 0;
        do {
            for (l = nn; l >= 1; l--) {
                s = std::fabs(a[l - 1][l - 1]) + std::fabs(a[l][l]);
                if (s == 0) s = anorm;
                if (std::fabs(a[l][l - 1]) + s == s) { a[l][l - 1] = 0; break; }
            }
            x = a[nn][nn];
            if (l == nn) {
                w[(size_t)nn--] = C(x + t, 0);
            } else {
                y = a[nn - 1][nn - 1];
                ww = a[nn][nn - 1] * a[nn - 1][nn];
                if (l == nn - 1) {
                    p = 0.5 * (y - x);
                    q = p * p + ww;
                    z = std::sqrt(std::fabs(q));
                    x += t;
                    if (q >= 0) {
                        z = p + sign(z, p);
                        double r1 = x + z, r2 = r1;
                        if (z != 0) r2 = x - ww / z;
                        w[(size_t)nn - 1] = C(r1, 0);
                        w[(size_t)nn] = C(r2, 0);
                    } else {
                        w[(size_t)nn - 1] = C(x + p, z);
                        w[(size_t)nn] = C(x + p, -z);
                    }
                    nn -= 2;
                } else {
                    if (its == 60) return false;
                    if (its == 10 || its == 20) {
                        t += x;
                        for (int i = 0; i <= nn; i++) a[i][i] -= x;
                        s = std::fabs(a[nn][nn - 1]) + std::fabs(a[nn - 1][nn - 2]);
                        y = x = 0.75 * s;
                        ww = -0.4375 * s * s;
                    }
                    ++its;
                    for (m = nn - 2; m >= l; m--) {
                        z = a[m][m];
                        r = x - z;
                        s = y - z;
                        p = (r * s - ww) / a[m + 1][m] + a[m][m + 1];
                        q = a[m + 1][m + 1] - z - r - s;
                        r = a[m + 2][m + 1];
                        s = std::fabs(p) + std::fabs(q) + std::fabs(r);
                        p /= s; q /= s; r /= s;
                        if (m == l) break;
                        u = std::fabs(a[m][m - 1]) * (std::fabs(q) + std::fabs(r));
                        v = std::fabs(p) * (std::fabs(a[m - 1][m - 1]) + std::fabs(z) + std::fabs(a[m + 1][m + 1]));
                        if (u + v == v) break;
                    }
                    for (int i = m + 2; i <= nn; i++) {
                        a[i][i - 2] = 0;
                        if (i != m + 2) a[i][i - 3] = 0;
                    }
                    for (int k = m; k <= nn - 1; k++) {
                        if (k != m) {
                            p = a[k][k - 1];
                            q = a[k + 1][k - 1];
                            r = 0;
                            if (k != nn - 1) r = a[k + 2][k - 1];
                            if ((x = std::fabs(p) + std::fabs(q) + std::fabs(r)) != 0) { p /= x; q /= x; r /= x; }
                        }
                        if ((s = sign(std::sqrt(p * p + q * q + r * r), p)) != 0) {
                            if (k == m) {
                                if (l != m) a[k][k - 1] = -a[k][k - 1];
                            } else {
                                a[k][k - 1] = -s * x;
                            }
                            p += s;
                            x = p / s; y = q / s; z = r / s;
                            q /= p; r /= p;
                            for (int j = k; j <= nn; j++) {
                                p = a[k][j] + q * a[k + 1][j];
                                if (k != nn - 1) { p += r * a[k + 2][j]; a[k + 2][j] -= p * z; }
                                a[k + 1][j] -= p * y;
                                a[k][j] -= p * x;
                            }
                            int mmin = nn < k + 3 ? nn : k + 3;
                            for (int i = l; i <= mmin; i++) {
                                p = x * a[i][k] + y * a[i][k + 1];
                                if (k != nn - 1) { p += z * a[i][k + 2]; a[i][k + 2] -= p * r; }
                                a[i][k + 1] -= p * q;
                                a[i][k] -= p;
                            }
                        }
                    }
                }
            }
        } while (l < nn - 1);
    }
    return true;
}

std::vector<C> eigGeneral(Interp& I, const Value& am, const char* fn) {
    M* x = mp(am);
    int64_t n = x->r;
    std::vector<std::vector<double>> a((size_t)n, std::vector<double>((size_t)n));
    for (int64_t i = 0; i < n; i++) for (int64_t j = 0; j < n; j++) a[(size_t)i][(size_t)j] = at(x, i, j);
    std::vector<C> w;
    if (!hqr(a, w)) I.raise("RuntimeError", std::string(fn) + "(): algorytm QR nie zbiegł");
    std::stable_sort(w.begin(), w.end(), [](const C& p, const C& q) {
        if (p.real() != q.real()) return p.real() > q.real();
        return p.imag() > q.imag();
    });
    return w;
}
Value complexOrReal(const std::vector<C>& w) {
    bool real = true;
    for (auto& c : w) if (c.imag() != 0) real = false;
    if (!real) return complexList(w);
    std::vector<double> r;
    for (auto& c : w) r.push_back(c.real());
    return rowV(r);
}
// eigvals(A): wartości własne dowolnej macierzy kwadratowej (macierz 1xN albo lista liczb zespolonych)
Value fEigvals(Interp& I, Value, Args& a) {
    Value am = squareArg(I, a, 0, "eigvals");
    return complexOrReal(eigGeneral(I, am, "eigvals"));
}

// ---------------------------------------------------------------- funkcje macierzowe
Value luSolveV(Interp& I, const Value& A, const Value& B) {
    static int id = intern("solve");
    return I.call2(I.builtins->find(id)->v, A, B);
}
Value addScaled(const Value& a, const Value& b, double f) {
    Value o = newMat(mp(a)->r, mp(a)->c);
    for (size_t i = 0; i < mp(a)->d.size(); i++) mp(o)->d[i] = mp(a)->d[i] + f * mp(b)->d[i];
    return o;
}
double norm1(const Value& a) {
    M* x = mp(a);
    double best = 0;
    for (int64_t j = 0; j < x->c; j++) { double s = 0; for (int64_t i = 0; i < x->r; i++) s += std::fabs(at(x, i, j)); best = std::max(best, s); }
    return best;
}
// expm(A): skalowanie i podnoszenie do kwadratu z aproksymacją Padégo rzędu 6
Value fExpm(Interp& I, Value, Args& a) {
    Value A = squareArg(I, a, 0, "expm");
    int64_t n = mp(A)->r;
    double nrm = norm1(A);
    int sq = 0;
    if (nrm > 0.5) { sq = std::max(0, (int)std::ceil(std::log2(nrm / 0.5))); for (double& d : mp(A)->d) d /= std::pow(2.0, sq); }
    const int q = 6;
    double c = 0.5;
    Value X = A;
    Value N = addScaled(identity(n), A, c), D = addScaled(identity(n), A, -c);
    bool pos = true;
    for (int k = 2; k <= q; k++) {
        c = c * (q - k + 1) / (k * (2 * q - k + 1));
        X = mmul(A, X);
        N = addScaled(N, X, c);
        D = addScaled(D, X, pos ? c : -c);
        pos = !pos;
    }
    Value E = luSolveV(I, D, N);
    for (int k = 0; k < sq; k++) E = mmul(E, E);
    return E;
}
// sqrtm(A): iteracja Denmana–Beaversa
Value sqrtmDB(Interp& I, const Value& A, const char* fn) {
    int64_t n = mp(A)->r;
    Value Y = A, Z = identity(n);
    static int invId = intern("inv");
    Value invF = I.builtins->find(invId)->v;
    for (int it = 0; it < 100; it++) {
        Value Yi = I.call1(invF, Y), Zi = I.call1(invF, Z);
        Value Yn = addScaled(Y, Zi, 1.0), Zn = addScaled(Z, Yi, 1.0);
        double diff = 0;
        for (size_t i = 0; i < mp(Yn)->d.size(); i++) {
            mp(Yn)->d[i] *= 0.5;
            mp(Zn)->d[i] *= 0.5;
            diff = std::max(diff, std::fabs(mp(Yn)->d[i] - mp(Y)->d[i]));
        }
        Y = Yn; Z = Zn;
        for (double d : mp(Y)->d) if (!std::isfinite(d)) I.raise("ValueError", std::string(fn) + "(): macierz nie ma rzeczywistego pierwiastka");
        if (diff < 1e-14 * std::max(1.0, norm1(Y))) break;
    }
    return Y;
}
Value fSqrtm(Interp& I, Value, Args& a) { return sqrtmDB(I, squareArg(I, a, 0, "sqrtm"), "sqrtm"); }
// logm(A): odwrotne skalowanie (pierwiastkowanie) i szereg log(I + X)
Value fLogm(Interp& I, Value, Args& a) {
    Value A = squareArg(I, a, 0, "logm");
    int64_t n = mp(A)->r;
    int k = 0;
    for (; k < 40; k++) {
        if (norm1(addScaled(A, identity(n), -1.0)) < 0.25) break;
        A = sqrtmDB(I, A, "logm");
    }
    Value X = addScaled(A, identity(n), -1.0), P = X, S = X;
    for (int i = 2; i < 60; i++) {
        P = mmul(P, X);
        S = addScaled(S, P, (i % 2 ? 1.0 : -1.0) / i);
        if (norm1(P) / i < 1e-17) break;
    }
    for (double& d : mp(S)->d) d *= std::pow(2.0, k);
    return S;
}
// mldivide(A, b): odpowiednik A \ b (układ kwadratowy: LU, prostokątny: najmniejsze kwadraty)
Value fMldivide(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "mldivide");
    Value A = toMat(I, a.pos[0]);
    static int ls = intern("lstsq");
    if (mp(A)->r == mp(A)->c) return luSolveV(I, a.pos[0], a.pos[1]);
    return I.call2(I.builtins->find(ls)->v, a.pos[0], a.pos[1]);
}

// ---------------------------------------------------------------- wielomiany (współczynniki od najwyższej potęgi)
std::vector<double> convVec(const std::vector<double>& x, const std::vector<double>& y) {
    if (x.empty() || y.empty()) return {};
    std::vector<double> o(x.size() + y.size() - 1, 0.0);
    for (size_t i = 0; i < x.size(); i++) for (size_t j = 0; j < y.size(); j++) o[i + j] += x[i] * y[j];
    return o;
}
Value fConv(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "conv");
    auto x = vecOf(I, a.pos[0]), y = vecOf(I, a.pos[1]);
    auto o = convVec(x, y);
    std::string mode = a.pos.size() > 2 ? strOf(I, a.pos[2]) : strOf(I, kw(a, "mode", mkStr("full")));
    if (mode == "same") {
        size_t start = (y.size() - 1) / 2 + ((y.size() - 1) % 2);
        start = (o.size() - x.size()) / 2 + ((o.size() - x.size()) % 2);
        o = std::vector<double>(o.begin() + (std::ptrdiff_t)start, o.begin() + (std::ptrdiff_t)(start + x.size()));
    } else if (mode == "valid") {
        if (y.size() > x.size()) o.clear();
        else o = std::vector<double>(o.begin() + (std::ptrdiff_t)(y.size() - 1), o.begin() + (std::ptrdiff_t)x.size());
    } else if (mode != "full") I.raise("ValueError", "conv(): tryb musi być 'full', 'same' albo 'valid'");
    return rowV(o);
}
Value fDeconv(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "deconv");
    auto u = vecOf(I, a.pos[0]), v = vecOf(I, a.pos[1]);
    if (v.empty() || v[0] == 0) I.raise("ValueError", "deconv(): pierwszy współczynnik dzielnika nie może być zerem");
    if (u.size() < v.size()) return mkTuple({rowV({0.0}), rowV(u)});
    std::vector<double> q(u.size() - v.size() + 1), r = u;
    for (size_t i = 0; i < q.size(); i++) {
        q[i] = r[i] / v[0];
        for (size_t j = 0; j < v.size(); j++) r[i + j] -= q[i] * v[j];
    }
    return mkTuple({rowV(q), rowV(r)});
}
std::vector<C> polyRoots(Interp& I, std::vector<double> p) {
    while (!p.empty() && p[0] == 0) p.erase(p.begin());
    size_t zeros = 0;
    while (!p.empty() && p.back() == 0) { p.pop_back(); zeros++; }
    std::vector<C> w;
    if (p.size() > 1) {
        int64_t n = (int64_t)p.size() - 1;
        Value cm = newMat(n, n);
        for (int64_t j = 0; j < n; j++) at(mp(cm), 0, j) = -p[(size_t)j + 1] / p[0];
        for (int64_t i = 1; i < n; i++) at(mp(cm), i, i - 1) = 1;
        w = eigGeneral(I, cm, "roots");
    }
    for (size_t i = 0; i < zeros; i++) w.emplace_back(0, 0);
    return w;
}
Value fRoots(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "roots");
    return complexOrReal(polyRoots(I, vecOf(I, a.pos[0])));
}
Value fPoly(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "poly");
    std::vector<C> r;
    if (!complexSeq(I, a.pos[0], r)) I.raise("TypeError", "poly(): oczekiwano listy pierwiastków");
    std::vector<C> p = {C(1, 0)};
    for (auto& z : r) {
        p.push_back(C(0, 0));
        for (size_t i = p.size() - 1; i > 0; i--) p[i] -= z * p[i - 1];
    }
    std::vector<double> o;
    for (auto& c : p) o.push_back(c.real());
    return rowV(o);
}
Value fPolyder(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "polyder");
    auto p = vecOf(I, a.pos[0]);
    std::vector<double> o;
    for (size_t i = 0; i + 1 < p.size(); i++) o.push_back(p[i] * (double)(p.size() - 1 - i));
    if (o.empty()) o.push_back(0);
    return rowV(o);
}
Value fPolyint(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "polyint");
    auto p = vecOf(I, a.pos[0]);
    std::vector<double> o;
    for (size_t i = 0; i < p.size(); i++) o.push_back(p[i] / (double)(p.size() - i));
    o.push_back(a.pos.size() > 1 ? argNum(I, a, 1, "polyint") : 0.0);
    return rowV(o);
}

// ---------------------------------------------------------------- FFT
void fftPow2(std::vector<C>& x, bool inverse) {
    size_t n = x.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
    }
    std::vector<C> root(n / 2 + 1);   // tablica pierwiastków z jedności (dokładniejsza niż mnożenie narastające)
    for (size_t k = 0; k <= n / 2; k++) {
        if (k == 0) root[k] = C(1, 0);
        else if (4 * k == n) root[k] = C(0, inverse ? 1 : -1);
        else if (2 * k == n) root[k] = C(-1, 0);
        else { double ang = 2 * kPi * (double)k / (double)n * (inverse ? 1 : -1); root[k] = C(std::cos(ang), std::sin(ang)); }
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        size_t stride = n / len;
        for (size_t i = 0; i < n; i += len) {
            for (size_t k = 0; k < len / 2; k++) {
                C u = x[i + k], v = x[i + k + len / 2] * root[k * stride];
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
            }
        }
    }
}
// dowolna długość: algorytm Bluesteina (splot przez FFT o długości potęgi dwójki)
void fftAny(std::vector<C>& x, bool inverse) {
    size_t n = x.size();
    if (n <= 1) return;
    if ((n & (n - 1)) == 0) { fftPow2(x, inverse); }
    else {
        size_t m = 1;
        while (m < 2 * n - 1) m <<= 1;
        std::vector<C> w(n), A(m, C(0, 0)), B(m, C(0, 0));
        for (size_t k = 0; k < n; k++) {
            double ang = kPi * (double)((k * k) % (2 * n)) / (double)n * (inverse ? 1 : -1);
            w[k] = C(std::cos(ang), std::sin(ang));
            A[k] = x[k] * w[k];
        }
        B[0] = std::conj(w[0]);
        for (size_t k = 1; k < n; k++) B[k] = B[m - k] = std::conj(w[k]);
        fftPow2(A, false);
        fftPow2(B, false);
        for (size_t i = 0; i < m; i++) A[i] *= B[i];
        fftPow2(A, true);
        for (size_t k = 0; k < n; k++) x[k] = A[k] / (double)m * w[k];
    }
    if (inverse) for (auto& c : x) c /= (double)n;
}
std::vector<C> fftInput(Interp& I, Args& a, const char* fn) {
    if (a.pos.empty()) I.raise("TypeError", std::string(fn) + "(): brak danych");
    std::vector<C> x;
    if (!complexSeq(I, a.pos[0], x)) I.raise("TypeError", std::string(fn) + "(): oczekiwano wektora liczb (rzeczywistych lub zespolonych)");
    Value nv = argOrKw(a, 1, "n");
    if (!nv.isNone()) x.resize((size_t)std::max<int64_t>(0, nv.isInt() ? nv.i : (int64_t)nv.num()), C(0, 0));
    return x;
}
// fft(x) -> lista liczb zespolonych; abs(), angle(), real(), imag() działają na takiej liście (zwracają macierz)
Value fFft(Interp& I, Value, Args& a) {
    auto x = fftInput(I, a, "fft");
    fftAny(x, false);
    return complexList(x);
}
// ifft(X) -> macierz rzeczywista, jeśli część urojona jest pomijalna; inaczej lista liczb zespolonych
Value fIfft(Interp& I, Value, Args& a) {
    auto x = fftInput(I, a, "ifft");
    fftAny(x, true);
    double mx = 0, im = 0;
    for (auto& c : x) { mx = std::max(mx, std::abs(c)); im = std::max(im, std::fabs(c.imag())); }
    if (im <= 1e-12 * std::max(1.0, mx)) {
        std::vector<double> r;
        for (auto& c : x) r.push_back(c.real());
        return rowV(r);
    }
    return complexList(x);
}
Value fFftfreq(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "fftfreq");
    int64_t n = argInt(I, a, 0, "fftfreq");
    double d = a.pos.size() > 1 ? argNum(I, a, 1, "fftfreq") : 1.0;
    std::vector<double> f((size_t)n);
    for (int64_t i = 0; i < n; i++) f[(size_t)i] = (double)(i < (n + 1) / 2 ? i : i - n) / ((double)n * d);
    return rowV(f);
}
Value fFftshift(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "fftshift");
    std::vector<Value> items = isM(a.pos[0]) ? std::vector<Value>() : I.toVector(a.pos[0]);
    if (isM(a.pos[0])) {
        auto x = vecOf(I, a.pos[0]);   // macierz zespolona: błąd zamiast zgubienia części urojonej
        std::rotate(x.begin(), x.begin() + (std::ptrdiff_t)((x.size() + 1) / 2), x.end());
        return likeV(a.pos[0], x);
    }
    std::rotate(items.begin(), items.begin() + (std::ptrdiff_t)((items.size() + 1) / 2), items.end());
    return mkList(items);
}
// filter(b, a, x): filtr cyfrowy IIR / FIR (postać bezpośrednia II transponowana)
Value fFilter(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "filter");
    auto b = vecOf(I, a.pos[0]), av = vecOf(I, a.pos[1]), x = vecOf(I, a.pos[2]);
    if (av.empty() || av[0] == 0) I.raise("ValueError", "filter(): a[0] nie może być zerem");
    size_t n = std::max(b.size(), av.size());
    b.resize(n, 0.0);
    av.resize(n, 0.0);
    for (size_t i = 0; i < n; i++) { b[i] /= av[0]; if (i) av[i] /= av[0]; }
    std::vector<double> z(n, 0.0), y(x.size());
    for (size_t k = 0; k < x.size(); k++) {
        y[k] = b[0] * x[k] + z[0];
        for (size_t i = 1; i < n; i++) z[i - 1] = b[i] * x[k] + (i < n - 1 ? z[i] : 0.0) - av[i] * y[k];
    }
    return likeV(a.pos[2], y);
}
Value window(Interp& I, Args& a, const char* fn, double a0, double a1, double a2) {
    argCount(I, a, 1, 1, fn);
    int64_t n = argInt(I, a, 0, fn);
    std::vector<double> w((size_t)std::max<int64_t>(n, 0));
    for (int64_t i = 0; i < n; i++) {
        double t = n > 1 ? 2 * kPi * (double)i / (double)(n - 1) : 0;
        w[(size_t)i] = n == 1 ? 1.0 : a0 - a1 * std::cos(t) + a2 * std::cos(2 * t);
    }
    return rowV(w);
}
Value fHamming(Interp& I, Value, Args& a) { return window(I, a, "hamming", 0.54, 0.46, 0); }
Value fHann(Interp& I, Value, Args& a) { return window(I, a, "hann", 0.5, 0.5, 0); }
Value fBlackman(Interp& I, Value, Args& a) { return window(I, a, "blackman", 0.42, 0.5, 0.08); }
Value fXcorr(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "xcorr");
    auto x = vecOf(I, a.pos[0]), y = a.pos.size() > 1 ? vecOf(I, a.pos[1]) : x;
    std::reverse(y.begin(), y.end());
    return rowV(convVec(x, y));
}

// abs / real / imag / angle / conj na listach liczb (np. wyniku fft): wynik jest macierzą (conj: listą)
Value g_prev[5];
Value seqMap(Interp& I, Args& a, int which) {
    if (a.pos.size() == 1 && (isKind(a.pos[0], Kind::List) || isKind(a.pos[0], Kind::Tuple))) {
        std::vector<C> x;
        if (complexSeq(I, a.pos[0], x) && !x.empty()) {
            if (which == 4) { for (auto& c : x) c = std::conj(c); return complexList(x); }
            std::vector<double> o;
            for (auto& c : x) o.push_back(which == 0 ? std::abs(c) : which == 1 ? c.real() : which == 2 ? c.imag() : std::arg(c));
            return rowV(o);
        }
    }
    return I.call(g_prev[which], a);
}
Value wAbs(Interp& I, Value, Args& a) { return seqMap(I, a, 0); }
Value wReal(Interp& I, Value, Args& a) { return seqMap(I, a, 1); }
Value wImag(Interp& I, Value, Args& a) { return seqMap(I, a, 2); }
Value wAngle(Interp& I, Value, Args& a) { return seqMap(I, a, 3); }
Value wConj(Interp& I, Value, Args& a) { return seqMap(I, a, 4); }

// ---------------------------------------------------------------- pliki: .npy, tekst
Value fSaveNpy(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "save_npy");
    Value m = toMat(I, a.pos[1]);
    M* x = mp(m);
    std::string shape = x->r == 1 ? "(" + std::to_string(x->c) + ",)" : "(" + std::to_string(x->r) + ", " + std::to_string(x->c) + ")";
    std::string hdr = "{'descr': '<f8', 'fortran_order': False, 'shape': " + shape + ", }";
    while ((10 + hdr.size() + 1) % 64 != 0) hdr += ' ';
    hdr += '\n';
    std::string out = std::string("\x93NUMPY\x01\x00", 8);
    out += (char)(hdr.size() & 255);
    out += (char)(hdr.size() >> 8);
    out += hdr;
    out.append((const char*)x->d.data(), x->d.size() * 8);
    if (!writeAllFile(strOf(I, a.pos[0]), out)) I.raise("OSError", "save_npy(): nie można zapisać pliku '" + strOf(I, a.pos[0]) + "'");
    return Value();
}
Value fLoadNpy(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "load_npy");
    std::string path = strOf(I, a.pos[0]), s;
    std::FILE* f = openFileUtf8(path, "rb");
    if (!f) I.raise("FileNotFoundError", "load_npy(): nie można otworzyć pliku '" + path + "'");
    char buf[65536];
    size_t got;
    while ((got = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, got);
    std::fclose(f);
    if (s.size() < 10 || s.compare(0, 6, "\x93NUMPY") != 0) I.raise("ValueError", "load_npy(): to nie jest plik .npy");
    size_t hlen, hoff;
    if (s[6] == 1) { hlen = (unsigned char)s[8] | ((size_t)(unsigned char)s[9] << 8); hoff = 10; }
    else { hlen = (unsigned char)s[8] | ((size_t)(unsigned char)s[9] << 8) | ((size_t)(unsigned char)s[10] << 16) | ((size_t)(unsigned char)s[11] << 24); hoff = 12; }
    std::string hdr = s.substr(hoff, hlen);
    auto field = [&](const std::string& key) {
        size_t p = hdr.find("'" + key + "'");
        if (p == std::string::npos) I.raise("ValueError", "load_npy(): brak pola '" + key + "' w nagłówku");
        p = hdr.find(':', p) + 1;
        while (p < hdr.size() && hdr[p] == ' ') p++;
        size_t e = hdr[p] == '(' ? hdr.find(')', p) + 1 : hdr.find(',', p);
        return hdr.substr(p, e - p);
    };
    std::string descr = field("descr"), shape = field("shape");
    bool fortran = field("fortran_order").find("True") != std::string::npos;
    descr.erase(std::remove(descr.begin(), descr.end(), '\''), descr.end());
    std::vector<int64_t> dims;
    for (size_t i = 0; i < shape.size();) {
        if (std::isdigit((unsigned char)shape[i])) { size_t e = i; while (e < shape.size() && std::isdigit((unsigned char)shape[e])) e++; dims.push_back(std::stoll(shape.substr(i, e - i))); i = e; }
        else i++;
    }
    if (dims.size() > 2) I.raise("ValueError", "load_npy(): obsługiwane są tablice 1- i 2-wymiarowe");
    int64_t r = dims.size() == 2 ? dims[0] : 1, c = dims.empty() ? 1 : dims.back();
    char kind = descr.size() > 1 ? descr[1] : '?';
    int width = descr.size() > 2 ? std::atoi(descr.c_str() + 2) : 0;
    if (descr[0] == '>') I.raise("ValueError", "load_npy(): kolejność bajtów big-endian nie jest obsługiwana");
    const char* p = s.data() + hoff + hlen;
    if ((size_t)(r * c * width) > s.size() - hoff - hlen) I.raise("ValueError", "load_npy(): plik jest obcięty");
    Value m = newMat(r, c);
    for (int64_t k = 0; k < r * c; k++) {
        double v = 0;
        const char* q = p + k * width;
        if (kind == 'f' && width == 8) std::memcpy(&v, q, 8);
        else if (kind == 'f' && width == 4) { float t; std::memcpy(&t, q, 4); v = t; }
        else if (kind == 'i' && width == 8) { int64_t t; std::memcpy(&t, q, 8); v = (double)t; }
        else if (kind == 'i' && width == 4) { int32_t t; std::memcpy(&t, q, 4); v = t; }
        else if (kind == 'i' && width == 2) { int16_t t; std::memcpy(&t, q, 2); v = t; }
        else if ((kind == 'i' || kind == 'b') && width == 1) v = (signed char)*q;
        else if (kind == 'u' && width == 1) v = (unsigned char)*q;
        else if (kind == 'u' && width == 2) { uint16_t t; std::memcpy(&t, q, 2); v = t; }
        else if (kind == 'u' && width == 4) { uint32_t t; std::memcpy(&t, q, 4); v = t; }
        else if (kind == 'u' && width == 8) { uint64_t t; std::memcpy(&t, q, 8); v = (double)t; }
        else I.raise("ValueError", "load_npy(): nieobsługiwany typ danych '" + descr + "'");
        if (fortran && dims.size() == 2) at(mp(m), k % r, k / r) = v; else mp(m)->d[(size_t)k] = v;
    }
    return m;
}
// writematrix(A, plik, sep = ",") / readmatrix(plik, sep = none, skip = 0)
Value fWritematrix(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "writematrix");
    Value m = toMat(I, a.pos[0]);
    std::string sep = strOf(I, argOrKw(a, 2, "sep", mkStr(","))), out;
    M* x = mp(m);
    char buf[40];
    for (int64_t i = 0; i < x->r; i++) {
        for (int64_t j = 0; j < x->c; j++) {
            if (j) out += sep;
            std::snprintf(buf, sizeof buf, "%.17g", at(x, i, j));
            out += buf;
        }
        out += '\n';
    }
    if (!writeAllFile(strOf(I, a.pos[1]), out)) I.raise("OSError", "writematrix(): nie można zapisać pliku '" + strOf(I, a.pos[1]) + "'");
    return Value();
}
Value fReadmatrix(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "readmatrix");
    std::string path = strOf(I, a.pos[0]), s;
    if (!readAllFile(path, s)) I.raise("FileNotFoundError", "readmatrix(): nie można otworzyć pliku '" + path + "'");
    Value sepV = argOrKw(a, 1, "sep");
    std::string sep = sepV.isNone() ? "" : strOf(I, sepV);
    int64_t skip = 0;
    if (const Value* sk = a.getKw(intern("skip"))) skip = sk->i;
    std::vector<std::vector<double>> rows;
    size_t pos = 0;
    int64_t lineNo = 0;
    while (pos < s.size()) {
        size_t e = s.find('\n', pos);
        if (e == std::string::npos) e = s.size();
        std::string line = s.substr(pos, e - pos);
        pos = e + 1;
        if (lineNo++ < skip) continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        std::vector<double> row;
        const char* p = line.c_str();
        bool bad = false;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            char* end;
            double v = std::strtod(p, &end);
            if (end == p) { bad = true; break; }
            row.push_back(v);
            p = end;
            while (*p == ' ' || *p == '\t') p++;
            if (!sep.empty() && std::strncmp(p, sep.c_str(), sep.size()) == 0) p += sep.size();
            else if (sep.empty() && (*p == ',' || *p == ';')) p++;
        }
        if (bad) {
            if (rows.empty()) continue;   // wiersz nagłówka
            I.raise("ValueError", "readmatrix(): nieprawidłowa liczba w linii " + std::to_string(lineNo));
        }
        if (!rows.empty() && row.size() != rows[0].size()) I.raise("ValueError", "readmatrix(): linia " + std::to_string(lineNo) + " ma inną liczbę kolumn");
        rows.push_back(row);
    }
    Value m = newMat((int64_t)rows.size(), rows.empty() ? 0 : (int64_t)rows[0].size());
    for (size_t i = 0; i < rows.size(); i++) std::copy(rows[i].begin(), rows[i].end(), mp(m)->d.begin() + (std::ptrdiff_t)(i * rows[0].size()));
    return m;
}

const std::pair<const char*, NativeFn> kExtraMethods[] = {
    {"cumprod", fCumprod}, {"fliplr", fFliplr}, {"flipud", fFlipud}, {"flip", fFlip}, {"rot90", fRot90}, {"circshift", fCircshift},
    {"squeeze", fSqueeze}, {"triu", fTriu}, {"tril", fTril}, {"diff", fDiff}, {"unique", fUnique},
};

} // namespace

bool numericMethod(int name, NativeFn& out) {
    for (auto& m : kExtraMethods) if (intern(m.first) == name) { out = m.second; return true; }
    return false;
}

void installNumeric2(Interp& I, const EnvRef& builtins);   // numeric2.cpp

void installNumeric(Interp& I, const EnvRef& builtins) {
    auto def = [&](const char* n, NativeFn f) { builtins->define(intern(n), mkBuiltin(n, f)); };
    for (auto& m : kExtraMethods) def(m.first, m.second);
    def("dot", fDot); def("cross", fCross); def("cumtrapz", fCumtrapz); def("gradient", fGradient);
    def("lu", fLu); def("qr", fQr); def("chol", fChol); def("svd", fSvd); def("svdvals", fSvdvals); def("pinv", fPinv);
    def("cond", fCond); def("null", fNull); def("orth", fOrth); def("eigvals", fEigvals); def("expm", fExpm);
    def("sqrtm", fSqrtm); def("logm", fLogm); def("mldivide", fMldivide);
    def("conv", fConv); def("deconv", fDeconv); def("roots", fRoots); def("poly", fPoly); def("polyder", fPolyder); def("polyint", fPolyint);
    def("fft", fFft); def("ifft", fIfft); def("fftfreq", fFftfreq); def("fftshift", fFftshift); def("filter_signal", fFilter);
    def("hamming", fHamming); def("hann", fHann); def("blackman", fBlackman); def("xcorr", fXcorr);
    def("save_npy", fSaveNpy); def("load_npy", fLoadNpy); def("writematrix", fWritematrix); def("readmatrix", fReadmatrix);
    const char* names[5] = {"abs", "real", "imag", "angle", "conj"};
    NativeFn wraps[5] = {wAbs, wReal, wImag, wAngle, wConj};
    for (int i = 0; i < 5; i++) {
        Var* v = builtins->find(intern(names[i]));
        if (!v) continue;
        g_prev[i] = v->v;
        def(names[i], wraps[i]);
    }
    for (auto& c : {std::pair<const char*, double>{"inf", INFINITY}, {"nan", NAN}})
        if (!builtins->find(intern(c.first))) builtins->define(intern(c.first), Value::flt(c.second));
    def("lfilter", fFilter);
    installNumeric2(I, builtins);
}

} // namespace ax
