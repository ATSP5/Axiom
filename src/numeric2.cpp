// Axiom — obliczenia numeryczne (cz. 2): równania różniczkowe, optymalizacja, całkowanie, interpolacja,
// rozkłady prawdopodobieństwa i testy statystyczne.
#include "numeric.h"
#include <algorithm>
#include <numeric>

namespace ax {

using namespace nat;
using namespace num;

namespace {

const double kPi = 3.14159265358979323846;

double kwNum(const Args& a, const char* name, double d) {
    Value v = kw(a, name);
    return v.isNone() ? d : v.num();
}

// ---------------------------------------------------------------- równania różniczkowe
// f(t, y) -> dy/dt; y jest liczbą (gdy y0 jest liczbą) albo macierzą 1xN
struct OdeFn {
    Interp& I;
    Value f;
    bool scalar;
    std::vector<double> operator()(double t, const std::vector<double>& y) {
        Value yv = scalar ? Value::flt(y[0]) : rowV(y);
        Value r = I.call2(f, Value::flt(t), yv);
        std::vector<double> d = vecOf(I, r);
        if (d.size() != y.size())
            I.raise("ValueError", "funkcja prawej strony zwróciła " + std::to_string(d.size()) + " wartości, oczekiwano " + std::to_string(y.size()));
        return d;
    }
};
Value odeResult(const std::vector<double>& ts, const std::vector<std::vector<double>>& ys) {
    size_t n = ys.empty() ? 0 : ys[0].size();
    Value Y = newMat((int64_t)ys.size(), (int64_t)n);
    for (size_t i = 0; i < ys.size(); i++) std::copy(ys[i].begin(), ys[i].end(), mp(Y)->d.begin() + (std::ptrdiff_t)(i * n));
    return mkTuple({rowV(ts), Y});
}
// ode45(f, [t0, t1], y0, rtol = 1e-6, atol = 1e-9, max_step = 0) -> (t, Y); metoda Dormanda–Prince'a 5(4)
// Gdy przedział czasu ma więcej niż 2 punkty, rozwiązanie jest zwracane dokładnie w tych punktach.
Value fOde45(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "ode45");
    std::vector<double> span = vecOf(I, a.pos[1]);
    if (span.size() < 2) I.raise("ValueError", "ode45(): przedział czasu musi mieć co najmniej 2 punkty [t0, t1]");
    OdeFn f{I, a.pos[0], a.pos[2].isNum()};
    std::vector<double> y = vecOf(I, a.pos[2]);
    double rtol = kwNum(a, "rtol", 1e-6), atol = kwNum(a, "atol", 1e-9), hmax = kwNum(a, "max_step", 0);
    double t = span[0], tEnd = span.back(), dir = tEnd >= t ? 1 : -1;
    size_t n = y.size();
    static const double c2 = 1.0 / 5, c3 = 3.0 / 10, c4 = 4.0 / 5, c5 = 8.0 / 9;
    static const double a21 = 1.0 / 5, a31 = 3.0 / 40, a32 = 9.0 / 40, a41 = 44.0 / 45, a42 = -56.0 / 15, a43 = 32.0 / 9,
                        a51 = 19372.0 / 6561, a52 = -25360.0 / 2187, a53 = 64448.0 / 6561, a54 = -212.0 / 729,
                        a61 = 9017.0 / 3168, a62 = -355.0 / 33, a63 = 46732.0 / 5247, a64 = 49.0 / 176, a65 = -5103.0 / 18656,
                        b1 = 35.0 / 384, b3 = 500.0 / 1113, b4 = 125.0 / 192, b5 = -2187.0 / 6784, b6 = 11.0 / 84,
                        e1 = 71.0 / 57600, e3 = -71.0 / 16695, e4 = 71.0 / 1920, e5 = -17253.0 / 339200, e6 = 22.0 / 525, e7 = -1.0 / 40;
    std::vector<double> ts{t};
    std::vector<std::vector<double>> ys{y};
    bool dense = span.size() > 2;
    size_t nextOut = 1;
    std::vector<double> k1 = f(t, y), k2, k3, k4, k5, k6, k7, yt(n), yn(n);
    double h = hmax > 0 ? hmax : std::fabs(tEnd - t) / 100;
    {   // krok początkowy z normy pochodnej
        double d0 = 0, d1 = 0;
        for (size_t i = 0; i < n; i++) { double sc = atol + rtol * std::fabs(y[i]); d0 += (y[i] / sc) * (y[i] / sc); d1 += (k1[i] / sc) * (k1[i] / sc); }
        d0 = std::sqrt(d0 / n); d1 = std::sqrt(d1 / n);
        double h0 = (d0 < 1e-5 || d1 < 1e-5) ? 1e-6 : 0.01 * d0 / d1;
        h = std::min(h, std::max(h0, 1e-12));
    }
    int64_t steps = 0, maxSteps = (int64_t)kwNum(a, "max_steps", 2000000);
    while ((tEnd - t) * dir > 1e-14 * std::max(1.0, std::fabs(tEnd))) {
        if (++steps > maxSteps) I.raise("RuntimeError", "ode45(): przekroczono limit kroków (układ sztywny? zmniejsz przedział albo tolerancję)");
        if (hmax > 0) h = std::min(h, hmax);
        double target = dense ? span[nextOut] : tEnd;
        bool hit = false;
        if ((t + dir * h - target) * dir >= 0) { h = std::fabs(target - t); hit = true; }
        double hs = dir * h;
        for (size_t i = 0; i < n; i++) yt[i] = y[i] + hs * a21 * k1[i];
        k2 = f(t + c2 * hs, yt);
        for (size_t i = 0; i < n; i++) yt[i] = y[i] + hs * (a31 * k1[i] + a32 * k2[i]);
        k3 = f(t + c3 * hs, yt);
        for (size_t i = 0; i < n; i++) yt[i] = y[i] + hs * (a41 * k1[i] + a42 * k2[i] + a43 * k3[i]);
        k4 = f(t + c4 * hs, yt);
        for (size_t i = 0; i < n; i++) yt[i] = y[i] + hs * (a51 * k1[i] + a52 * k2[i] + a53 * k3[i] + a54 * k4[i]);
        k5 = f(t + c5 * hs, yt);
        for (size_t i = 0; i < n; i++) yt[i] = y[i] + hs * (a61 * k1[i] + a62 * k2[i] + a63 * k3[i] + a64 * k4[i] + a65 * k5[i]);
        k6 = f(t + hs, yt);
        for (size_t i = 0; i < n; i++) yn[i] = y[i] + hs * (b1 * k1[i] + b3 * k3[i] + b4 * k4[i] + b5 * k5[i] + b6 * k6[i]);
        k7 = f(t + hs, yn);
        double err = 0;
        for (size_t i = 0; i < n; i++) {
            double e = hs * (e1 * k1[i] + e3 * k3[i] + e4 * k4[i] + e5 * k5[i] + e6 * k6[i] + e7 * k7[i]);
            double sc = atol + rtol * std::max(std::fabs(y[i]), std::fabs(yn[i]));
            err += (e / sc) * (e / sc);
        }
        err = std::sqrt(err / n);
        if (!(err <= 1.0) && h > 1e-14 * std::max(1.0, std::fabs(t))) {   // odrzucenie kroku
            h *= std::max(0.2, 0.9 * std::pow(err, -0.2));
            if (!std::isfinite(h)) I.raise("ArithmeticError", "ode45(): rozwiązanie przestało być skończone");
            continue;
        }
        t = hit ? target : t + hs;
        y = yn;
        k1 = k7;
        if (!dense || hit) { ts.push_back(t); ys.push_back(y); }
        if (dense && hit) { nextOut++; if (nextOut >= span.size()) break; }
        h *= err == 0 ? 5.0 : std::min(5.0, std::max(0.2, 0.9 * std::pow(err, -0.2)));
    }
    return odeResult(ts, ys);
}
// rk4(f, [t0, t1], y0, n = 100): klasyczna metoda Rungego–Kutty ze stałym krokiem
Value fRk4(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 4, "rk4");
    std::vector<double> span = vecOf(I, a.pos[1]);
    if (span.size() < 2) I.raise("ValueError", "rk4(): przedział czasu musi mieć postać [t0, t1]");
    OdeFn f{I, a.pos[0], a.pos[2].isNum()};
    std::vector<double> y = vecOf(I, a.pos[2]);
    int64_t steps = a.pos.size() > 3 ? argInt(I, a, 3, "rk4") : (int64_t)kwNum(a, "n", 100);
    if (steps < 1) I.raise("ValueError", "rk4(): liczba kroków musi być dodatnia");
    double t = span[0], h = (span.back() - span[0]) / (double)steps;
    size_t n = y.size();
    std::vector<double> ts{t}, yt(n);
    std::vector<std::vector<double>> ys{y};
    for (int64_t s = 0; s < steps; s++) {
        auto k1 = f(t, y);
        for (size_t i = 0; i < n; i++) yt[i] = y[i] + 0.5 * h * k1[i];
        auto k2 = f(t + 0.5 * h, yt);
        for (size_t i = 0; i < n; i++) yt[i] = y[i] + 0.5 * h * k2[i];
        auto k3 = f(t + 0.5 * h, yt);
        for (size_t i = 0; i < n; i++) yt[i] = y[i] + h * k3[i];
        auto k4 = f(t + h, yt);
        for (size_t i = 0; i < n; i++) y[i] += h / 6 * (k1[i] + 2 * k2[i] + 2 * k3[i] + k4[i]);
        t = span[0] + h * (double)(s + 1);
        ts.push_back(t);
        ys.push_back(y);
    }
    return odeResult(ts, ys);
}

// ---------------------------------------------------------------- miejsca zerowe i minimalizacja
double brent(Interp& I, const Value& f, double a, double b, double fa, double fb, double tol) {
    double c = a, fc = fa, d = b - a, e = d;
    for (int it = 0; it < 200; it++) {
        if ((fb > 0) == (fc > 0)) { c = a; fc = fa; d = e = b - a; }
        if (std::fabs(fc) < std::fabs(fb)) { a = b; b = c; c = a; fa = fb; fb = fc; fc = fa; }
        double tol1 = 2 * 2.220446049250313e-16 * std::fabs(b) + 0.5 * tol, xm = 0.5 * (c - b);
        if (std::fabs(xm) <= tol1 || fb == 0) return b;
        if (std::fabs(e) >= tol1 && std::fabs(fa) > std::fabs(fb)) {
            double s = fb / fa, p, q;
            if (a == c) { p = 2 * xm * s; q = 1 - s; }
            else { double qq = fa / fc, r = fb / fc; p = s * (2 * xm * qq * (qq - r) - (b - a) * (r - 1)); q = (qq - 1) * (r - 1) * (s - 1); }
            if (p > 0) q = -q;
            p = std::fabs(p);
            if (2 * p < std::min(3 * xm * q - std::fabs(tol1 * q), std::fabs(e * q))) { e = d; d = p / q; }
            else { d = xm; e = d; }
        } else { d = xm; e = d; }
        a = b; fa = fb;
        b += std::fabs(d) > tol1 ? d : (xm > 0 ? tol1 : -tol1);
        fb = callNum(I, f, b, "fzero()");
    }
    return b;
}
// fzero(f, x0) albo fzero(f, [a, b]): miejsce zerowe funkcji jednej zmiennej (metoda Brenta)
Value fFzero(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "fzero");
    double tol = kwNum(a, "tol", 1e-14);
    std::vector<double> x0 = vecOf(I, a.pos[1]);
    double lo, hi, flo, fhi;
    if (x0.size() >= 2) {
        lo = x0[0]; hi = x0[1];
        flo = callNum(I, a.pos[0], lo, "fzero()");
        fhi = callNum(I, a.pos[0], hi, "fzero()");
        if (flo != 0 && fhi != 0 && (flo > 0) == (fhi > 0)) I.raise("ValueError", "fzero(): funkcja ma ten sam znak na obu końcach przedziału");
    } else {
        double x = x0.empty() ? 0 : x0[0], fx = callNum(I, a.pos[0], x, "fzero()");
        if (fx == 0) return Value::flt(x);
        double dx = x != 0 ? std::fabs(x) / 50 : 0.02;
        lo = hi = x; flo = fhi = fx;
        bool found = false;
        for (int it = 0; it < 200 && !found; it++) {
            lo = x - dx; flo = callNum(I, a.pos[0], lo, "fzero()");
            if ((flo > 0) != (fx > 0) || flo == 0) { hi = x; fhi = fx; found = true; break; }
            hi = x + dx; fhi = callNum(I, a.pos[0], hi, "fzero()");
            if ((fhi > 0) != (fx > 0) || fhi == 0) { lo = x; flo = fx; found = true; break; }
            dx *= 1.6;
        }
        if (!found) I.raise("ValueError", "fzero(): nie znaleziono przedziału ze zmianą znaku w pobliżu punktu startowego");
    }
    if (flo == 0) return Value::flt(lo);
    if (fhi == 0) return Value::flt(hi);
    return Value::flt(brent(I, a.pos[0], lo, hi, flo, fhi, tol));
}
// fminbnd(f, a, b) -> (x, f(x)): minimum funkcji jednej zmiennej na przedziale (złoty podział + interpolacja)
Value fFminbnd(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "fminbnd");
    double lo = argNum(I, a, 1, "fminbnd"), hi = argNum(I, a, 2, "fminbnd"), tol = kwNum(a, "tol", 1e-10);
    const double cg = 0.3819660112501051;
    double x = lo + cg * (hi - lo), w = x, v = x, fx = callNum(I, a.pos[0], x, "fminbnd()"), fw = fx, fv = fx, d = 0, e = 0;
    for (int it = 0; it < 500; it++) {
        double xm = 0.5 * (lo + hi), tol1 = tol * std::fabs(x) + 1e-12, tol2 = 2 * tol1;
        if (std::fabs(x - xm) <= tol2 - 0.5 * (hi - lo)) break;
        bool golden = true;
        if (std::fabs(e) > tol1) {
            double r = (x - w) * (fx - fv), q = (x - v) * (fx - fw), p = (x - v) * q - (x - w) * r;
            q = 2 * (q - r);
            if (q > 0) p = -p;
            q = std::fabs(q);
            double et = e;
            e = d;
            if (std::fabs(p) < std::fabs(0.5 * q * et) && p > q * (lo - x) && p < q * (hi - x)) {
                d = p / q;
                double u = x + d;
                if (u - lo < tol2 || hi - u < tol2) d = xm > x ? tol1 : -tol1;
                golden = false;
            }
        }
        if (golden) { e = x >= xm ? lo - x : hi - x; d = cg * e; }
        double u = std::fabs(d) >= tol1 ? x + d : x + (d > 0 ? tol1 : -tol1), fu = callNum(I, a.pos[0], u, "fminbnd()");
        if (fu <= fx) {
            if (u >= x) lo = x; else hi = x;
            v = w; fv = fw; w = x; fw = fx; x = u; fx = fu;
        } else {
            if (u < x) lo = u; else hi = u;
            if (fu <= fw || w == x) { v = w; fv = fw; w = u; fw = fu; }
            else if (fu <= fv || v == x || v == w) { v = u; fv = fu; }
        }
    }
    return mkTuple({Value::flt(x), Value::flt(fx)});
}
// fminsearch(f, x0) -> (x, f(x)): minimum funkcji wielu zmiennych metodą Neldera–Meada (bez pochodnych)
Value fFminsearch(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "fminsearch");
    bool scalar = a.pos[1].isNum();
    std::vector<double> x0 = vecOf(I, a.pos[1]);
    size_t n = x0.size();
    if (n == 0) I.raise("ValueError", "fminsearch(): pusty punkt startowy");
    double tolx = kwNum(a, "tol", 1e-9), tolf = kwNum(a, "tolf", 1e-12);
    int64_t maxIter = (int64_t)kwNum(a, "max_iter", 400.0 * (double)n);
    Value fn = a.pos[0], like = a.pos[1];
    auto f = [&](const std::vector<double>& x) {
        Value r = I.call1(fn, scalar ? Value::flt(x[0]) : likeV(like, x));
        if (isM(r) && mp(r)->d.size() == 1) return mp(r)->d[0];
        if (!r.isNum()) I.raise("TypeError", "fminsearch(): funkcja celu powinna zwrócić liczbę, nie '" + I.typeName(r) + "'");
        return r.num();
    };
    std::vector<std::vector<double>> s(n + 1, x0);
    for (size_t i = 0; i < n; i++) s[i + 1][i] = x0[i] != 0 ? x0[i] * 1.05 : 0.00025;
    std::vector<double> fv(n + 1);
    for (size_t i = 0; i <= n; i++) fv[i] = f(s[i]);
    std::vector<size_t> idx(n + 1);
    for (int64_t it = 0; it < maxIter; it++) {
        std::iota(idx.begin(), idx.end(), 0);
        std::sort(idx.begin(), idx.end(), [&](size_t p, size_t q) { return fv[p] < fv[q]; });
        size_t best = idx[0], worst = idx[n], second = idx[n - 1];
        double dx = 0;
        for (size_t i = 1; i <= n; i++) for (size_t j = 0; j < n; j++) dx = std::max(dx, std::fabs(s[idx[i]][j] - s[best][j]));
        if (dx <= tolx * std::max(1.0, std::fabs(s[best][0])) && std::fabs(fv[worst] - fv[best]) <= tolf * std::max(1.0, std::fabs(fv[best]))) break;
        std::vector<double> c(n, 0.0);
        for (size_t i = 0; i <= n; i++) if (i != worst) for (size_t j = 0; j < n; j++) c[j] += s[i][j] / (double)n;
        auto point = [&](double coef) { std::vector<double> p(n); for (size_t j = 0; j < n; j++) p[j] = c[j] + coef * (s[worst][j] - c[j]); return p; };
        std::vector<double> xr = point(-1.0);
        double fr = f(xr);
        if (fr < fv[best]) {
            std::vector<double> xe = point(-2.0);
            double fe = f(xe);
            if (fe < fr) { s[worst] = xe; fv[worst] = fe; } else { s[worst] = xr; fv[worst] = fr; }
        } else if (fr < fv[second]) {
            s[worst] = xr; fv[worst] = fr;
        } else {
            bool outside = fr < fv[worst];
            std::vector<double> xc = point(outside ? -0.5 : 0.5);
            double fc = f(xc);
            if (fc < (outside ? fr : fv[worst])) { s[worst] = xc; fv[worst] = fc; }
            else {
                for (size_t i = 0; i <= n; i++) {
                    if (i == best) continue;
                    for (size_t j = 0; j < n; j++) s[i][j] = s[best][j] + 0.5 * (s[i][j] - s[best][j]);
                    fv[i] = f(s[i]);
                }
            }
        }
    }
    size_t best = (size_t)(std::min_element(fv.begin(), fv.end()) - fv.begin());
    return mkTuple({scalar ? Value::flt(s[best][0]) : likeV(like, s[best]), Value::flt(fv[best])});
}

// ---------------------------------------------------------------- całkowanie i różniczkowanie
// kwadratura Gaussa–Kronroda G7K15 z adaptacyjnym podziałem przedziału
double gk15(const std::function<double(double)>& f, double a, double b, double& err) {
    static const double xk[8] = {0.991455371120812639206854697526329, 0.949107912342758524526189684047851, 0.864864423359769072789712788640926,
                                 0.741531185599394439863864773280788, 0.586087235467691130294144838258730, 0.405845151377397166906606412076961,
                                 0.207784955007898467600689403773245, 0.0};
    static const double wk[8] = {0.022935322010529224963732008058970, 0.063092092629978553290700663189204, 0.104790010322250183839876322541518,
                                 0.140653259715525918745189590510238, 0.169004726639267902826583426598550, 0.190350578064785409913256402421014,
                                 0.204432940075298892414161999234649, 0.209482141084727828012999174891714};
    static const double wg[4] = {0.129484966168869693270611432679082, 0.279705391489276667901467771423780, 0.381830050505118944950369775488975,
                                 0.417959183673469387755102040816327};
    double c = 0.5 * (a + b), h = 0.5 * (b - a), fc = f(c), rk = wk[7] * fc, rg = wg[3] * fc;
    for (int i = 0; i < 7; i++) {
        double f1 = f(c - h * xk[i]), f2 = f(c + h * xk[i]);
        rk += wk[i] * (f1 + f2);
        if (i % 2 == 1) rg += wg[i / 2] * (f1 + f2);
    }
    err = std::fabs((rk - rg) * h);
    return rk * h;
}
double adaptive(Interp& I, const std::function<double(double)>& f, double a, double b, double atol, double rtol, const char* fn) {
    struct Seg { double a, b, v, e; };
    std::vector<Seg> segs;
    double e0, v0 = gk15(f, a, b, e0);
    segs.push_back({a, b, v0, e0});
    double total = v0, err = e0;
    for (int it = 0; it < 2000; it++) {
        if (err <= std::max(atol, rtol * std::fabs(total))) return total;
        size_t worst = 0;
        for (size_t i = 1; i < segs.size(); i++) if (segs[i].e > segs[worst].e) worst = i;
        Seg s = segs[worst];
        double m = 0.5 * (s.a + s.b), e1, e2;
        if (m == s.a || m == s.b) break;
        double v1 = gk15(f, s.a, m, e1), v2 = gk15(f, m, s.b, e2);
        segs[worst] = {s.a, m, v1, e1};
        segs.push_back({m, s.b, v2, e2});
        total = 0; err = 0;
        for (auto& g : segs) { total += g.v; err += g.e; }
    }
    if (!std::isfinite(total)) I.raise("ArithmeticError", std::string(fn) + "(): całka jest rozbieżna albo funkcja zwraca wartości nieskończone");
    return total;
}
// przedziały nieskończone: podstawienie x = t / (1 - t^2)
double integrate(Interp& I, const std::function<double(double)>& f, double a, double b, double atol, double rtol, const char* fn) {
    if (a == b) return 0;
    if (a > b) return -integrate(I, f, b, a, atol, rtol, fn);
    if (std::isinf(a) || std::isinf(b)) {
        auto g = [&](double t) {
            double den = 1 - t * t;
            if (den <= 0) return 0.0;
            double v = f(t / den) * (1 + t * t) / (den * den);
            return std::isfinite(v) ? v : 0.0;
        };
        double lo = std::isinf(a) ? -1 : (std::sqrt(1 + 4 * a * a) - 1) / (2 * a == 0 ? 1 : 2 * a);
        double hi = std::isinf(b) ? 1 : (std::sqrt(1 + 4 * b * b) - 1) / (2 * b == 0 ? 1 : 2 * b);
        if (a == 0) lo = 0;
        if (b == 0) hi = 0;
        return adaptive(I, g, lo, hi, atol, rtol, fn);
    }
    return adaptive(I, f, a, b, atol, rtol, fn);
}
Value fIntegral(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "integral");
    Value fn = a.pos[0];
    auto f = [&](double x) { return callNum(I, fn, x, "integral()"); };
    return Value::flt(integrate(I, f, argNum(I, a, 1, "integral"), argNum(I, a, 2, "integral"), kwNum(a, "atol", 1e-10), kwNum(a, "rtol", 1e-8), "integral"));
}
// integral2(f, xa, xb, ya, yb): f(x, y); granice y mogą być funkcjami x
Value fIntegral2(Interp& I, Value, Args& a) {
    argCount(I, a, 5, 5, "integral2");
    Value fn = a.pos[0], ya = a.pos[3], yb = a.pos[4];
    double atol = kwNum(a, "atol", 1e-8), rtol = kwNum(a, "rtol", 1e-6);
    auto bound = [&](const Value& b, double x) { return b.isNum() ? b.num() : callNum(I, b, x, "integral2()"); };
    auto outer = [&](double x) {
        auto inner = [&](double y) {
            Value r = I.call2(fn, Value::flt(x), Value::flt(y));
            if (!r.isNum()) I.raise("TypeError", "integral2(): funkcja powinna zwrócić liczbę");
            return r.num();
        };
        return integrate(I, inner, bound(ya, x), bound(yb, x), atol, rtol, "integral2");
    };
    return Value::flt(integrate(I, outer, argNum(I, a, 1, "integral2"), argNum(I, a, 2, "integral2"), atol, rtol, "integral2"));
}
// derivative(f, x, n = 1, h = auto): pochodna numeryczna (różnice centralne z ekstrapolacją Richardsona)
Value fDerivative(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "derivative");
    double x = argNum(I, a, 1, "derivative");
    int64_t n = (int64_t)kwNum(a, "n", 1);
    double h = kwNum(a, "h", (n == 1 ? 1e-3 : 1e-2) * std::max(1.0, std::fabs(x)));
    Value fn = a.pos[0];
    auto f = [&](double t) { return callNum(I, fn, t, "derivative()"); };
    auto d1 = [&](double s) { return (f(x + s) - f(x - s)) / (2 * s); };
    auto d2 = [&](double s) { return (f(x + s) - 2 * f(x) + f(x - s)) / (s * s); };
    if (n == 1) return Value::flt((4 * d1(h / 2) - d1(h)) / 3);
    if (n == 2) return Value::flt((4 * d2(h / 2) - d2(h)) / 3);
    I.raise("ValueError", "derivative(): obsługiwane są pochodne rzędu 1 i 2");
}

// ---------------------------------------------------------------- interpolacja
void checkXY(Interp& I, const std::vector<double>& x, const std::vector<double>& y, const char* fn, size_t minN) {
    if (x.size() != y.size()) I.raise("ValueError", std::string(fn) + "(): x i y mają różne długości");
    if (x.size() < minN) I.raise("ValueError", std::string(fn) + "(): potrzeba co najmniej " + std::to_string(minN) + " punktów");
    for (size_t i = 1; i < x.size(); i++) if (!(x[i] > x[i - 1])) I.raise("ValueError", std::string(fn) + "(): wartości x muszą być ściśle rosnące");
}
size_t segOf(const std::vector<double>& x, double q) {
    if (q <= x.front()) return 0;
    if (q >= x.back()) return x.size() - 2;
    return (size_t)(std::upper_bound(x.begin(), x.end(), q) - x.begin()) - 1;
}
Value evalMany(Interp& I, const Value& q, const std::function<double(double)>& f) {
    if (q.isNum()) return Value::flt(f(q.num()));
    std::vector<double> xs = vecOf(I, q);
    for (double& v : xs) v = f(v);
    if (isM(q)) { Value o = newMat(mp(q)->r, mp(q)->c); mp(o)->d = xs; return o; }
    return rowV(xs);
}
// spline(x, y, xq): sześcienna funkcja sklejana z warunkiem "not-a-knot" (jak w MATLAB)
Value fSpline(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "spline");
    std::vector<double> x = vecOf(I, a.pos[0]), y = vecOf(I, a.pos[1]);
    checkXY(I, x, y, "spline", 2);
    size_t n = x.size();
    std::vector<double> m(n, 0.0);   // drugie pochodne w węzłach
    if (n >= 3) {
        std::vector<double> h(n - 1);
        for (size_t i = 0; i + 1 < n; i++) h[i] = x[i + 1] - x[i];
        // układ (n x n) rozwiązywany eliminacją Gaussa: wiersze brzegowe not-a-knot nie są trójdiagonalne
        std::vector<std::vector<double>> A(n, std::vector<double>(n + 1, 0.0));
        for (size_t i = 1; i + 1 < n; i++) {
            A[i][i - 1] = h[i - 1];
            A[i][i] = 2 * (h[i - 1] + h[i]);
            A[i][i + 1] = h[i];
            A[i][n] = 6 * ((y[i + 1] - y[i]) / h[i] - (y[i] - y[i - 1]) / h[i - 1]);
        }
        if (n == 3) { A[0][0] = 1; A[0][1] = -1; A[2][1] = -1; A[2][2] = 1; }   // parabola przez 3 punkty
        else {
            A[0][0] = h[1]; A[0][1] = -(h[0] + h[1]); A[0][2] = h[0];
            A[n - 1][n - 3] = h[n - 2]; A[n - 1][n - 2] = -(h[n - 3] + h[n - 2]); A[n - 1][n - 1] = h[n - 3];
        }
        for (size_t k = 0; k < n; k++) {
            size_t piv = k;
            for (size_t i = k + 1; i < n; i++) if (std::fabs(A[i][k]) > std::fabs(A[piv][k])) piv = i;
            std::swap(A[k], A[piv]);
            if (A[k][k] == 0) continue;
            for (size_t i = k + 1; i < n; i++) {
                double fct = A[i][k] / A[k][k];
                if (fct == 0) continue;
                for (size_t j = k; j <= n; j++) A[i][j] -= fct * A[k][j];
            }
        }
        for (size_t k = n; k-- > 0;) {
            double sum = A[k][n];
            for (size_t j = k + 1; j < n; j++) sum -= A[k][j] * m[j];
            m[k] = A[k][k] != 0 ? sum / A[k][k] : 0;
        }
    }
    return evalMany(I, a.pos[2], [&](double q) {
        size_t i = segOf(x, q);
        double h = x[i + 1] - x[i], A1 = (x[i + 1] - q) / h, B1 = (q - x[i]) / h;
        return A1 * y[i] + B1 * y[i + 1] + ((A1 * A1 * A1 - A1) * m[i] + (B1 * B1 * B1 - B1) * m[i + 1]) * h * h / 6;
    });
}
// pchip(x, y, xq): interpolacja Hermite'a zachowująca kształt (monotoniczność)
Value fPchip(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "pchip");
    std::vector<double> x = vecOf(I, a.pos[0]), y = vecOf(I, a.pos[1]);
    checkXY(I, x, y, "pchip", 2);
    size_t n = x.size();
    std::vector<double> h(n - 1), dl(n - 1), d(n, 0.0);
    for (size_t i = 0; i + 1 < n; i++) { h[i] = x[i + 1] - x[i]; dl[i] = (y[i + 1] - y[i]) / h[i]; }
    if (n == 2) d[0] = d[1] = dl[0];
    else {
        for (size_t i = 1; i + 1 < n; i++) {
            if (dl[i - 1] * dl[i] <= 0) d[i] = 0;
            else {
                double w1 = 2 * h[i] + h[i - 1], w2 = h[i] + 2 * h[i - 1];
                d[i] = (w1 + w2) / (w1 / dl[i - 1] + w2 / dl[i]);
            }
        }
        auto edge = [](double h0, double h1, double d0, double d1) {
            double v = ((2 * h0 + h1) * d0 - h0 * d1) / (h0 + h1);
            if (v * d0 <= 0) return 0.0;
            if (d0 * d1 <= 0 && std::fabs(v) > 3 * std::fabs(d0)) return 3 * d0;
            return v;
        };
        d[0] = edge(h[0], h[1], dl[0], dl[1]);
        d[n - 1] = edge(h[n - 2], h[n - 3], dl[n - 2], dl[n - 3]);
    }
    return evalMany(I, a.pos[2], [&](double q) {
        size_t i = segOf(x, q);
        double t = (q - x[i]) / h[i], t2 = t * t, t3 = t2 * t;
        return (2 * t3 - 3 * t2 + 1) * y[i] + (t3 - 2 * t2 + t) * h[i] * d[i] + (-2 * t3 + 3 * t2) * y[i + 1] + (t3 - t2) * h[i] * d[i + 1];
    });
}
// interp2(x, y, Z, xq, yq): interpolacja dwuliniowa; Z ma len(y) wierszy i len(x) kolumn
Value fInterp2(Interp& I, Value, Args& a) {
    argCount(I, a, 5, 5, "interp2");
    std::vector<double> x = vecOf(I, a.pos[0]), y = vecOf(I, a.pos[1]);
    Value Z = toMat(I, a.pos[2]);
    if (mp(Z)->r != (int64_t)y.size() || mp(Z)->c != (int64_t)x.size()) I.raise("ValueError", "interp2(): Z musi mieć len(y) wierszy i len(x) kolumn");
    if (x.size() < 2 || y.size() < 2) I.raise("ValueError", "interp2(): siatka musi mieć co najmniej 2 x 2 punkty");
    std::vector<double> xq = vecOf(I, a.pos[3]), yq = vecOf(I, a.pos[4]);
    if (xq.size() != yq.size()) I.raise("ValueError", "interp2(): xq i yq mają różne długości");
    std::vector<double> out(xq.size());
    for (size_t k = 0; k < xq.size(); k++) {
        if (xq[k] < x.front() || xq[k] > x.back() || yq[k] < y.front() || yq[k] > y.back()) { out[k] = NAN; continue; }
        size_t i = segOf(y, yq[k]), j = segOf(x, xq[k]);
        double ty = (yq[k] - y[i]) / (y[i + 1] - y[i]), tx = (xq[k] - x[j]) / (x[j + 1] - x[j]);
        M* z = mp(Z);
        out[k] = (1 - ty) * ((1 - tx) * at(z, (int64_t)i, (int64_t)j) + tx * at(z, (int64_t)i, (int64_t)j + 1)) +
                 ty * ((1 - tx) * at(z, (int64_t)i + 1, (int64_t)j) + tx * at(z, (int64_t)i + 1, (int64_t)j + 1));
    }
    if (a.pos[3].isNum()) return Value::flt(out[0]);
    if (isM(a.pos[3])) { Value o = newMat(mp(a.pos[3])->r, mp(a.pos[3])->c); mp(o)->d = out; return o; }
    return rowV(out);
}

// ---------------------------------------------------------------- funkcje specjalne i rozkłady
double gammaP(double a, double x) {   // regularyzowana niepełna funkcja gamma P(a, x)
    if (x <= 0) return 0;
    if (x < a + 1) {
        double ap = a, sum = 1 / a, del = sum;
        for (int n = 0; n < 500; n++) { ap += 1; del *= x / ap; sum += del; if (std::fabs(del) < std::fabs(sum) * 1e-16) break; }
        return sum * std::exp(-x + a * std::log(x) - std::lgamma(a));
    }
    double b = x + 1 - a, c = 1 / 1e-300, d = 1 / b, h = d;
    for (int i = 1; i < 500; i++) {
        double an = -i * (i - a);
        b += 2;
        d = an * d + b; if (std::fabs(d) < 1e-300) d = 1e-300;
        c = b + an / c; if (std::fabs(c) < 1e-300) c = 1e-300;
        d = 1 / d;
        double del = d * c;
        h *= del;
        if (std::fabs(del - 1) < 1e-16) break;
    }
    return 1 - std::exp(-x + a * std::log(x) - std::lgamma(a)) * h;
}
double betaCf(double a, double b, double x) {
    double qab = a + b, qap = a + 1, qam = a - 1, c = 1, d = 1 - qab * x / qap;
    if (std::fabs(d) < 1e-300) d = 1e-300;
    d = 1 / d;
    double h = d;
    for (int m = 1; m < 500; m++) {
        int m2 = 2 * m;
        double aa = m * (b - m) * x / ((qam + m2) * (a + m2));
        d = 1 + aa * d; if (std::fabs(d) < 1e-300) d = 1e-300;
        c = 1 + aa / c; if (std::fabs(c) < 1e-300) c = 1e-300;
        d = 1 / d;
        h *= d * c;
        aa = -(a + m) * (qab + m) * x / ((a + m2) * (qap + m2));
        d = 1 + aa * d; if (std::fabs(d) < 1e-300) d = 1e-300;
        c = 1 + aa / c; if (std::fabs(c) < 1e-300) c = 1e-300;
        d = 1 / d;
        double del = d * c;
        h *= del;
        if (std::fabs(del - 1) < 1e-16) break;
    }
    return h;
}
double betaI(double a, double b, double x) {   // regularyzowana niepełna funkcja beta I_x(a, b)
    if (x <= 0) return 0;
    if (x >= 1) return 1;
    double bt = std::exp(std::lgamma(a + b) - std::lgamma(a) - std::lgamma(b) + a * std::log(x) + b * std::log(1 - x));
    if (x < (a + 1) / (a + b + 2)) return bt * betaCf(a, b, x) / a;
    return 1 - bt * betaCf(b, a, 1 - x) / b;
}
double normCdf(double z) { return 0.5 * std::erfc(-z / std::sqrt(2.0)); }
double normInv(double p) {   // algorytm Acklama z jednym krokiem poprawki Halleya
    if (p <= 0) return -INFINITY;
    if (p >= 1) return INFINITY;
    static const double a[] = {-3.969683028665376e+01, 2.209460984245205e+02, -2.759285104469687e+02, 1.383577518672690e+02, -3.066479806614716e+01, 2.506628277459239e+00};
    static const double b[] = {-5.447609879822406e+01, 1.615858368580409e+02, -1.556989798598866e+02, 6.680131188771972e+01, -1.328068155288572e+01};
    static const double c[] = {-7.784894002430293e-03, -3.223964580411365e-01, -2.400758277161838e+00, -2.549732539343734e+00, 4.374664141464968e+00, 2.938163982698783e+00};
    static const double d[] = {7.784695709041462e-03, 3.224671290700398e-01, 2.445134137142996e+00, 3.754408661907416e+00};
    double q, x;
    if (p < 0.02425) { q = std::sqrt(-2 * std::log(p)); x = (((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) / ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1); }
    else if (p > 1 - 0.02425) { q = std::sqrt(-2 * std::log(1 - p)); x = -(((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) / ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1); }
    else { q = p - 0.5; double r = q * q; x = (((((a[0] * r + a[1]) * r + a[2]) * r + a[3]) * r + a[4]) * r + a[5]) * q / (((((b[0] * r + b[1]) * r + b[2]) * r + b[3]) * r + b[4]) * r + 1); }
    double e = normCdf(x) - p, u = e * std::sqrt(2 * kPi) * std::exp(x * x / 2);
    return x - u / (1 + x * u / 2);
}
double tCdf(double t, double v) {
    double x = v / (v + t * t), p = 0.5 * betaI(v / 2, 0.5, x);
    return t > 0 ? 1 - p : p;
}

// funkcja elementowa z parametrami: f(x, p1, p2)
Value distMap(Interp& I, Args& a, const char* fn, size_t nparams, const double* defaults, double (*f)(double, const double*)) {
    if (a.pos.empty() || a.pos.size() > 1 + nparams) I.raise("TypeError", std::string(fn) + "(): nieprawidłowa liczba argumentów");
    double p[3] = {0, 0, 0};
    for (size_t i = 0; i < nparams; i++) p[i] = a.pos.size() > 1 + i ? argNum(I, a, 1 + i, fn) : defaults[i];
    return evalMany(I, a.pos[0], [&](double x) { return f(x, p); });
}
#define DIST(fname, axname, np, d0, d1, expr) \
    Value fname(Interp& I, Value, Args& a) { \
        static const double defs[2] = {d0, d1}; \
        return distMap(I, a, axname, np, defs, [](double x, const double* p) -> double { (void)p; return expr; }); \
    }
DIST(fNormpdf, "normpdf", 2, 0, 1, std::exp(-0.5 * ((x - p[0]) / p[1]) * ((x - p[0]) / p[1])) / (p[1] * std::sqrt(2 * kPi)))
DIST(fNormcdf, "normcdf", 2, 0, 1, normCdf((x - p[0]) / p[1]))
DIST(fNorminv, "norminv", 2, 0, 1, p[0] + p[1] * normInv(x))
DIST(fExppdf, "exppdf", 1, 1, 0, x < 0 ? 0.0 : std::exp(-x / p[0]) / p[0])
DIST(fExpcdf, "expcdf", 1, 1, 0, x < 0 ? 0.0 : 1 - std::exp(-x / p[0]))
DIST(fUnifpdf, "unifpdf", 2, 0, 1, (x < p[0] || x > p[1]) ? 0.0 : 1 / (p[1] - p[0]))
DIST(fUnifcdf, "unifcdf", 2, 0, 1, x <= p[0] ? 0.0 : x >= p[1] ? 1.0 : (x - p[0]) / (p[1] - p[0]))
DIST(fTpdf, "tpdf", 1, 1, 0, std::exp(std::lgamma((p[0] + 1) / 2) - std::lgamma(p[0] / 2)) / std::sqrt(p[0] * kPi) * std::pow(1 + x * x / p[0], -(p[0] + 1) / 2))
DIST(fTcdf, "tcdf", 1, 1, 0, tCdf(x, p[0]))
DIST(fChi2pdf, "chi2pdf", 1, 1, 0, x <= 0 ? 0.0 : std::exp((p[0] / 2 - 1) * std::log(x) - x / 2 - (p[0] / 2) * std::log(2.0) - std::lgamma(p[0] / 2)))
DIST(fChi2cdf, "chi2cdf", 1, 1, 0, x <= 0 ? 0.0 : gammaP(p[0] / 2, x / 2))
DIST(fFcdf, "fcdf", 2, 1, 1, x <= 0 ? 0.0 : betaI(p[0] / 2, p[1] / 2, p[0] * x / (p[0] * x + p[1])))
DIST(fBinopdf, "binopdf", 2, 1, 0.5, (x < 0 || x > p[0] || x != std::floor(x)) ? 0.0 : std::exp(std::lgamma(p[0] + 1) - std::lgamma(x + 1) - std::lgamma(p[0] - x + 1) + (x == 0 ? 0.0 : x * std::log(p[1])) + (p[0] - x == 0 ? 0.0 : (p[0] - x) * std::log(1 - p[1]))))
DIST(fBinocdf, "binocdf", 2, 1, 0.5, x < 0 ? 0.0 : x >= p[0] ? 1.0 : 1 - betaI(std::floor(x) + 1, p[0] - std::floor(x), p[1]))
DIST(fPoisspdf, "poisspdf", 1, 1, 0, (x < 0 || x != std::floor(x)) ? 0.0 : std::exp(x * std::log(p[0]) - p[0] - std::lgamma(x + 1)))
DIST(fPoisscdf, "poisscdf", 1, 1, 0, x < 0 ? 0.0 : 1 - gammaP(std::floor(x) + 1, p[0]))
DIST(fErf, "erf", 0, 0, 0, std::erf(x))
DIST(fErfc, "erfc", 0, 0, 0, std::erfc(x))
DIST(fGamma, "gamma", 0, 0, 0, std::tgamma(x))
DIST(fGammaln, "gammaln", 0, 0, 0, std::lgamma(x))
DIST(fGammainc, "gammainc", 1, 1, 0, gammaP(p[0], x))
#undef DIST
Value fBeta(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "beta");
    double x = argNum(I, a, 0, "beta"), y = argNum(I, a, 1, "beta");
    return Value::flt(std::exp(std::lgamma(x) + std::lgamma(y) - std::lgamma(x + y)));
}
Value fBetainc(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "betainc");
    return Value::flt(betaI(argNum(I, a, 1, "betainc"), argNum(I, a, 2, "betainc"), argNum(I, a, 0, "betainc")));
}

// ---------------------------------------------------------------- statystyka opisowa i testy
double meanOf(const std::vector<double>& x) { return x.empty() ? NAN : std::accumulate(x.begin(), x.end(), 0.0) / (double)x.size(); }
double varOf(const std::vector<double>& x) {
    if (x.size() < 2) return NAN;
    double m = meanOf(x), s = 0;
    for (double v : x) s += (v - m) * (v - m);
    return s / (double)(x.size() - 1);
}
double quantileOf(std::vector<double> x, double p) {
    if (x.empty()) return NAN;
    std::sort(x.begin(), x.end());
    double pos = p * (double)(x.size() - 1);
    size_t i = (size_t)std::floor(pos);
    if (i + 1 >= x.size()) return x.back();
    return x[i] + (pos - (double)i) * (x[i + 1] - x[i]);
}
// quantile(x, p) (p w [0, 1], liczba albo wektor), prctile(x, p) (p w procentach)
Value quantileImpl(Interp& I, Args& a, const char* fn, double scale) {
    argCount(I, a, 2, 2, fn);
    std::vector<double> x = vecOf(I, a.pos[0]);
    return evalMany(I, a.pos[1], [&](double p) {
        p /= scale;
        if (p < 0 || p > 1) I.raise("ValueError", std::string(fn) + "(): rząd kwantyla poza zakresem");
        return quantileOf(x, p);
    });
}
Value fQuantile(Interp& I, Value, Args& a) { return quantileImpl(I, a, "quantile", 1); }
Value fPrctile(Interp& I, Value, Args& a) { return quantileImpl(I, a, "prctile", 100); }
Value fMode(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "mode");
    std::vector<double> x = vecOf(I, a.pos[0]);
    if (x.empty()) return Value::flt(NAN);
    std::sort(x.begin(), x.end());
    double best = x[0];
    size_t bc = 0;
    for (size_t i = 0; i < x.size();) {
        size_t j = i;
        while (j < x.size() && x[j] == x[i]) j++;
        if (j - i > bc) { bc = j - i; best = x[i]; }
        i = j;
    }
    return Value::flt(best);
}
// cov(x, y) -> liczba; cov(A) -> macierz kowariancji kolumn; corrcoef analogicznie
Value covCorr(Interp& I, Args& a, const char* fn, bool corr) {
    argCount(I, a, 1, 2, fn);
    std::vector<std::vector<double>> cols;
    if (a.pos.size() == 2) { cols.push_back(vecOf(I, a.pos[0])); cols.push_back(vecOf(I, a.pos[1])); }
    else {
        Value m = toMat(I, a.pos[0]);
        M* x = mp(m);
        if (x->r == 1) cols.push_back(x->d);
        else for (int64_t j = 0; j < x->c; j++) { std::vector<double> c; for (int64_t i = 0; i < x->r; i++) c.push_back(at(x, i, j)); cols.push_back(c); }
    }
    size_t k = cols.size(), n = cols[0].size();
    for (auto& c : cols) if (c.size() != n) I.raise("ValueError", std::string(fn) + "(): wektory mają różne długości");
    if (n < 2) I.raise("ValueError", std::string(fn) + "(): potrzeba co najmniej 2 obserwacji");
    Value o = newMat((int64_t)k, (int64_t)k);
    std::vector<double> mu(k);
    for (size_t i = 0; i < k; i++) mu[i] = meanOf(cols[i]);
    for (size_t i = 0; i < k; i++)
        for (size_t j = 0; j < k; j++) {
            double s = 0;
            for (size_t t = 0; t < n; t++) s += (cols[i][t] - mu[i]) * (cols[j][t] - mu[j]);
            at(mp(o), (int64_t)i, (int64_t)j) = s / (double)(n - 1);
        }
    if (corr) {
        std::vector<double> sd(k);
        for (size_t i = 0; i < k; i++) sd[i] = std::sqrt(at(mp(o), (int64_t)i, (int64_t)i));
        for (size_t i = 0; i < k; i++) for (size_t j = 0; j < k; j++) at(mp(o), (int64_t)i, (int64_t)j) /= sd[i] * sd[j];
    }
    if (a.pos.size() == 2) return Value::flt(at(mp(o), 0, 1));
    if (k == 1) return Value::flt(mp(o)->d[0]);
    return o;
}
Value fCov(Interp& I, Value, Args& a) { return covCorr(I, a, "cov", false); }
Value fCorrcoef(Interp& I, Value, Args& a) { return covCorr(I, a, "corrcoef", true); }
// ttest(x, mu = 0) -> (t, p); ttest2(x, y) -> (t, p) (test Welcha); obustronne
Value fTtest(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "ttest");
    std::vector<double> x = vecOf(I, a.pos[0]);
    if (x.size() < 2) I.raise("ValueError", "ttest(): potrzeba co najmniej 2 obserwacji");
    double mu = a.pos.size() > 1 ? argNum(I, a, 1, "ttest") : 0, n = (double)x.size();
    double t = (meanOf(x) - mu) / std::sqrt(varOf(x) / n);
    return mkTuple({Value::flt(t), Value::flt(2 * (1 - tCdf(std::fabs(t), n - 1)))});
}
Value fTtest2(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "ttest2");
    std::vector<double> x = vecOf(I, a.pos[0]), y = vecOf(I, a.pos[1]);
    if (x.size() < 2 || y.size() < 2) I.raise("ValueError", "ttest2(): potrzeba co najmniej 2 obserwacji w każdej próbie");
    double vx = varOf(x) / (double)x.size(), vy = varOf(y) / (double)y.size();
    double t = (meanOf(x) - meanOf(y)) / std::sqrt(vx + vy);
    double df = (vx + vy) * (vx + vy) / (vx * vx / (double)(x.size() - 1) + vy * vy / (double)(y.size() - 1));
    return mkTuple({Value::flt(t), Value::flt(2 * (1 - tCdf(std::fabs(t), df)))});
}
// chi2test(obserwowane, oczekiwane = równomierne) -> (chi2, p)
Value fChi2test(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "chi2test");
    std::vector<double> o = vecOf(I, a.pos[0]), e;
    if (a.pos.size() > 1) e = vecOf(I, a.pos[1]);
    else e.assign(o.size(), std::accumulate(o.begin(), o.end(), 0.0) / (double)o.size());
    if (o.size() != e.size() || o.size() < 2) I.raise("ValueError", "chi2test(): wektory muszą mieć tę samą długość (co najmniej 2)");
    double c = 0;
    for (size_t i = 0; i < o.size(); i++) c += (o[i] - e[i]) * (o[i] - e[i]) / e[i];
    return mkTuple({Value::flt(c), Value::flt(1 - gammaP((double)(o.size() - 1) / 2, c / 2))});
}
// linregress(x, y) -> (nachylenie, wyraz wolny, r, p, błąd standardowy nachylenia)
Value fLinregress(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "linregress");
    std::vector<double> x = vecOf(I, a.pos[0]), y = vecOf(I, a.pos[1]);
    if (x.size() != y.size() || x.size() < 3) I.raise("ValueError", "linregress(): potrzeba co najmniej 3 par (x, y)");
    double n = (double)x.size(), mx = meanOf(x), my = meanOf(y), sxx = 0, sxy = 0, syy = 0;
    for (size_t i = 0; i < x.size(); i++) { sxx += (x[i] - mx) * (x[i] - mx); sxy += (x[i] - mx) * (y[i] - my); syy += (y[i] - my) * (y[i] - my); }
    double slope = sxy / sxx, icpt = my - slope * mx, r = sxy / std::sqrt(sxx * syy);
    double se = std::sqrt(std::max(0.0, (syy - slope * sxy) / (n - 2)) / sxx);
    double t = se > 0 ? slope / se : INFINITY, p = std::isinf(t) ? 0 : 2 * (1 - tCdf(std::fabs(t), n - 2));
    return mkTuple({Value::flt(slope), Value::flt(icpt), Value::flt(r), Value::flt(p), Value::flt(se)});
}

} // namespace

void installNumeric2(Interp& I, const EnvRef& builtins) {
    auto def = [&](const char* n, NativeFn f) { builtins->define(intern(n), mkBuiltin(n, f)); };
    def("ode45", fOde45); def("ode23", fOde45); def("rk4", fRk4);
    def("fzero", fFzero); def("fminbnd", fFminbnd); def("fminsearch", fFminsearch);
    def("integral", fIntegral); def("quad", fIntegral); def("integral2", fIntegral2); def("derivative", fDerivative);
    def("spline", fSpline); def("pchip", fPchip); def("interp2", fInterp2);
    def("normpdf", fNormpdf); def("normcdf", fNormcdf); def("norminv", fNorminv); def("exppdf", fExppdf); def("expcdf", fExpcdf);
    def("unifpdf", fUnifpdf); def("unifcdf", fUnifcdf); def("tpdf", fTpdf); def("tcdf", fTcdf); def("chi2pdf", fChi2pdf);
    def("chi2cdf", fChi2cdf); def("fcdf", fFcdf); def("binopdf", fBinopdf); def("binocdf", fBinocdf); def("poisspdf", fPoisspdf);
    def("poisscdf", fPoisscdf); def("erf", fErf); def("erfc", fErfc); def("gamma", fGamma); def("gammaln", fGammaln);
    def("gammainc", fGammainc); def("beta", fBeta); def("betainc", fBetainc);
    def("quantile", fQuantile); def("prctile", fPrctile); def("mode", fMode); def("cov", fCov); def("corrcoef", fCorrcoef);
    def("ttest", fTtest); def("ttest2", fTtest2); def("chi2test", fChi2test); def("linregress", fLinregress);
    (void)I;
}

} // namespace ax
