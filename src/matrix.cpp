// Axiom — typ macierzowy (rdzeń sekcji 6 planu: obliczenia jak w MATLAB / Octave).
// Macierz f64 w pamięci ciągłej (wierszami). Literał mat[1, 2, 3; 4, 5, 6], indeksy od 0,
// A[i, j], A[:, 1], A[0:2, :], A[-1, :], A[A > 0], '*' = mnożenie macierzowe, '.*' './' '.^' element
// po elemencie, broadcasting (macierz + wektor / skalar), funkcje elementowe, redukcje po osi,
// algebra liniowa (LU, det, inv, solve, lstsq przez QR), polyfit / polyval, trapz, interp1.
#include "interp.h"
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <functional>
#include <numeric>
#include <random>

namespace ax {

namespace {

using M = MatrixObj;

std::shared_ptr<M> newM(int64_t r, int64_t c) { return std::make_shared<M>(r, c); }
Value V(std::shared_ptr<M> m) { return Value::obj(std::move(m)); }
M* mat(const Value& v) { return as<M>(v); }
bool isM(const Value& v) { return isKind(v, Kind::Matrix); }

std::mt19937_64& rng() { static std::mt19937_64 g(std::random_device{}()); return g; }

}   // namespace

Value mkMatrix(int64_t r, int64_t c, double fill) {
    auto m = newM(r, c);
    std::fill(m->d.begin(), m->d.end(), fill);
    return V(m);
}

namespace {

// ---------------------------------------------------------------- macierze zespolone
using Cx = std::complex<double>;
bool cplx(const M* m) { return !m->im.empty(); }
Cx cAt(const M* m, size_t i) { return {m->d[i], m->im.empty() ? 0.0 : m->im[i]}; }
void makeC(M* m) { if (m->im.empty()) m->im.assign(m->d.size(), 0.0); }
// jak w MATLAB-ie: macierz bez niezerowych części urojonych staje się rzeczywista
void normC(M* m) {
    if (!m->im.empty() && std::all_of(m->im.begin(), m->im.end(), [](double x) { return x == 0; })) m->im.clear();
}
[[noreturn]] void noComplex(Interp& I, const std::string& what) {
    I.raise("TypeError", what + ": macierze zespolone nie są obsługiwane (użyj real(A), imag(A) albo abs(A))");
}
Value scalarC(double re, double im) { return im == 0 ? Value::flt(re) : mkComplex(re, im); }

// Dowolna wartość -> macierz: macierz, liczba (1x1), lista liczb (wektor wierszowy), lista list.
// allowC: przyjmuje liczby zespolone i macierze zespolone; bez niego zgłasza błąd zamiast gubić część urojoną.
std::shared_ptr<M> toMx(Interp& I, const Value& v, const char* what, bool allowC) {
    if (isM(v)) {
        const M* s = mat(v);
        if (cplx(s) && !allowC) noComplex(I, what);
        auto m = newM(s->r, s->c);
        m->d = s->d;
        m->im = s->im;
        return m;
    }
    if (v.isNum()) { auto m = newM(1, 1); m->d[0] = v.num(); return m; }
    if (isKind(v, Kind::Complex)) {
        if (!allowC) noComplex(I, what);
        auto m = newM(1, 1);
        m->d[0] = as<ComplexObj>(v)->re;
        m->im = {as<ComplexObj>(v)->im};
        return m;
    }
    if (isKind(v, Kind::List) || isKind(v, Kind::Tuple) || isKind(v, Kind::Range)) {
        auto rows = I.toVector(v);
        if (rows.empty()) return newM(0, 0);
        bool anyC = false;
        auto add = [&](const Value& x, std::vector<double>& re, std::vector<double>& im) {
            if (x.isNum()) { re.push_back(x.num()); im.push_back(0); return; }
            if (isKind(x, Kind::Complex)) {
                if (!allowC) noComplex(I, what);
                re.push_back(as<ComplexObj>(x)->re);
                im.push_back(as<ComplexObj>(x)->im);
                anyC = true;
                return;
            }
            I.raise("TypeError", std::string(what) + ": elementy macierzy muszą być liczbami, nie '" + I.typeName(x) + "'");
        };
        bool nested = isKind(rows[0], Kind::List) || isKind(rows[0], Kind::Tuple) || isM(rows[0]);
        std::vector<double> re, im;
        int64_t nr = 1, nc = 0;
        if (!nested) {
            for (auto& x : rows) add(x, re, im);
            nc = (int64_t)re.size();
        } else {
            nr = 0;
            for (auto& r : rows) {
                size_t before = re.size();
                if (isM(r)) {
                    const M* s = mat(r);
                    if (cplx(s)) { if (!allowC) noComplex(I, what); anyC = true; }
                    for (size_t k = 0; k < s->d.size(); k++) { re.push_back(s->d[k]); im.push_back(cplx(s) ? s->im[k] : 0); }
                } else I.iterate(r, [&](const Value& x) { add(x, re, im); return true; });
                int64_t len = (int64_t)(re.size() - before);
                if (nr && len != nc) I.raise("ValueError", std::string(what) + ": wiersze mają różne długości");
                nc = len;
                nr++;
            }
        }
        auto m = newM(nr, nc);
        m->d = re;
        if (anyC) { m->im = im; normC(m.get()); }
        return m;
    }
    I.raise("TypeError", std::string(what) + ": nie można zamienić '" + I.typeName(v) + "' na macierz");
}
std::shared_ptr<M> toM(Interp& I, const Value& v, const char* what) { return toMx(I, v, what, false); }
std::shared_ptr<M> toMC(Interp& I, const Value& v, const char* what) { return toMx(I, v, what, true); }

std::string shapeStr(const M* m) { return std::to_string(m->r) + "x" + std::to_string(m->c); }

// Broadcasting: wymiary zgodne, gdy równe albo jeden z nich wynosi 1.
std::shared_ptr<M> broadcast(Interp& I, const M* a, const M* b, const char* opn, const std::function<double(double, double)>& f) {
    auto dim = [&](int64_t x, int64_t y) -> int64_t {
        if (x == y || y == 1) return x;
        if (x == 1) return y;
        I.raise("ValueError", std::string("niezgodne wymiary macierzy dla '") + opn + "': " + shapeStr(a) + " i " + shapeStr(b));
    };
    int64_t r = dim(a->r, b->r), c = dim(a->c, b->c);
    auto out = newM(r, c);
    for (int64_t i = 0; i < r; i++)
        for (int64_t j = 0; j < c; j++)
            out->d[i * c + j] = f(a->d[(a->r == 1 ? 0 : i) * a->c + (a->c == 1 ? 0 : j)], b->d[(b->r == 1 ? 0 : i) * b->c + (b->c == 1 ? 0 : j)]);
    return out;
}

std::shared_ptr<M> matmul(Interp& I, const M* a, const M* b) {
    if (a->c != b->r) I.raise("ValueError", "mnożenie macierzowe: niezgodne wymiary " + shapeStr(a) + " i " + shapeStr(b) +
                                          " (element po elemencie: '.*')");
    auto out = newM(a->r, b->c);
    for (int64_t i = 0; i < a->r; i++)
        for (int64_t k = 0; k < a->c; k++) {
            double x = a->d[i * a->c + k];
            if (x == 0) continue;
            const double* br = &b->d[k * b->c];
            double* orow = &out->d[i * b->c];
            for (int64_t j = 0; j < b->c; j++) orow[j] += x * br[j];
        }
    return out;
}

std::shared_ptr<M> cbroadcast(Interp& I, const M* a, const M* b, const char* opn, const std::function<Cx(Cx, Cx)>& f) {
    auto dim = [&](int64_t x, int64_t y) -> int64_t {
        if (x == y || y == 1) return x;
        if (x == 1) return y;
        I.raise("ValueError", std::string("niezgodne wymiary macierzy dla '") + opn + "': " + shapeStr(a) + " i " + shapeStr(b));
    };
    int64_t r = dim(a->r, b->r), c = dim(a->c, b->c);
    auto out = newM(r, c);
    makeC(out.get());
    for (int64_t i = 0; i < r; i++)
        for (int64_t j = 0; j < c; j++) {
            Cx z = f(cAt(a, (size_t)((a->r == 1 ? 0 : i) * a->c + (a->c == 1 ? 0 : j))), cAt(b, (size_t)((b->r == 1 ? 0 : i) * b->c + (b->c == 1 ? 0 : j))));
            out->d[(size_t)(i * c + j)] = z.real();
            out->im[(size_t)(i * c + j)] = z.imag();
        }
    normC(out.get());
    return out;
}

std::shared_ptr<M> cmatmul(Interp& I, const M* a, const M* b) {
    if (a->c != b->r) I.raise("ValueError", "mnożenie macierzowe: niezgodne wymiary " + shapeStr(a) + " i " + shapeStr(b) +
                                          " (element po elemencie: '.*')");
    auto out = newM(a->r, b->c);
    makeC(out.get());
    for (int64_t i = 0; i < a->r; i++)
        for (int64_t k = 0; k < a->c; k++) {
            Cx x = cAt(a, (size_t)(i * a->c + k));
            if (x == Cx(0, 0)) continue;
            for (int64_t j = 0; j < b->c; j++) {
                Cx z = x * cAt(b, (size_t)(k * b->c + j));
                out->d[(size_t)(i * b->c + j)] += z.real();
                out->im[(size_t)(i * b->c + j)] += z.imag();
            }
        }
    normC(out.get());
    return out;
}

std::shared_ptr<M> eye(int64_t n) {
    auto m = newM(n, n);
    for (int64_t i = 0; i < n; i++) m->d[i * n + i] = 1;
    return m;
}

// ---------------------------------------------------------------- LU z częściowym wyborem elementu głównego
struct LU { std::shared_ptr<M> lu; std::vector<int64_t> perm; int sign = 1; bool singular = false; };
LU luDecompose(Interp& I, const M* a) {
    if (a->r != a->c) I.raise("ValueError", "macierz musi być kwadratowa (" + shapeStr(a) + ")");
    int64_t n = a->r;
    LU res;
    res.lu = newM(n, n);
    res.lu->d = a->d;
    res.perm.resize((size_t)n);
    std::iota(res.perm.begin(), res.perm.end(), 0);
    auto& d = res.lu->d;
    double scale = 0;
    for (double x : a->d) scale = std::max(scale, std::fabs(x));
    double eps = 1e-12 * std::max(1.0, scale);
    for (int64_t k = 0; k < n; k++) {
        int64_t p = k;
        for (int64_t i = k + 1; i < n; i++) if (std::fabs(d[i * n + k]) > std::fabs(d[p * n + k])) p = i;
        if (std::fabs(d[p * n + k]) <= eps) { res.singular = true; continue; }
        if (p != k) {
            for (int64_t j = 0; j < n; j++) std::swap(d[k * n + j], d[p * n + j]);
            std::swap(res.perm[(size_t)k], res.perm[(size_t)p]);
            res.sign = -res.sign;
        }
        for (int64_t i = k + 1; i < n; i++) {
            double f = d[i * n + k] /= d[k * n + k];
            for (int64_t j = k + 1; j < n; j++) d[i * n + j] -= f * d[k * n + j];
        }
    }
    return res;
}
std::shared_ptr<M> luSolve(Interp& I, const LU& lu, const M* b) {
    if (lu.singular) I.raise("ValueError", "macierz osobliwa (wyznacznik 0) — dla układów nadokreślonych użyj lstsq()");
    int64_t n = lu.lu->r;
    if (b->r != n) I.raise("ValueError", "solve: prawa strona ma " + std::to_string(b->r) + " wierszy, oczekiwano " + std::to_string(n));
    auto x = newM(n, b->c);
    const auto& d = lu.lu->d;
    for (int64_t col = 0; col < b->c; col++) {
        std::vector<double> y((size_t)n);
        for (int64_t i = 0; i < n; i++) {
            double s = b->d[lu.perm[(size_t)i] * b->c + col];
            for (int64_t j = 0; j < i; j++) s -= d[i * n + j] * y[(size_t)j];
            y[(size_t)i] = s;
        }
        for (int64_t i = n - 1; i >= 0; i--) {
            double s = y[(size_t)i];
            for (int64_t j = i + 1; j < n; j++) s -= d[i * n + j] * x->d[j * b->c + col];
            x->d[i * b->c + col] = s / d[i * n + i];
        }
    }
    return x;
}
double det(Interp& I, const M* a) {
    if (a->r == 0) return 1;
    LU lu = luDecompose(I, a);
    if (lu.singular) return 0;
    double r = lu.sign;
    for (int64_t i = 0; i < a->r; i++) r *= lu.lu->d[i * a->r + i];
    return r;
}
std::shared_ptr<M> inv(Interp& I, const M* a) {
    LU lu = luDecompose(I, a);
    auto id = eye(a->r);
    return luSolve(I, lu, id.get());
}
// Najmniejsze kwadraty (QR Householdera): min ||A x - b||
std::shared_ptr<M> lstsq(Interp& I, const M* a, const M* b) {
    int64_t m = a->r, n = a->c;
    if (b->r != m) I.raise("ValueError", "lstsq: liczba wierszy A i b musi być równa");
    if (m < n) I.raise("ValueError", "lstsq: układ niedookreślony (mniej równań niż niewiadomych)");
    std::vector<double> q = a->d, rhs = b->d;
    int64_t k = b->c;
    for (int64_t j = 0; j < n; j++) {
        double norm = 0;
        for (int64_t i = j; i < m; i++) norm += q[i * n + j] * q[i * n + j];
        norm = std::sqrt(norm);
        if (norm < 1e-14) I.raise("ValueError", "lstsq: kolumny macierzy są liniowo zależne");
        double alpha = q[j * n + j] > 0 ? -norm : norm;
        std::vector<double> v((size_t)m, 0.0);
        v[(size_t)j] = q[j * n + j] - alpha;
        for (int64_t i = j + 1; i < m; i++) v[(size_t)i] = q[i * n + j];
        double vn = 0;
        for (int64_t i = j; i < m; i++) vn += v[(size_t)i] * v[(size_t)i];
        if (vn == 0) continue;
        auto apply = [&](std::vector<double>& mtx, int64_t cols, int64_t from) {
            for (int64_t c = from; c < cols; c++) {
                double s = 0;
                for (int64_t i = j; i < m; i++) s += v[(size_t)i] * mtx[i * cols + c];
                s = 2 * s / vn;
                for (int64_t i = j; i < m; i++) mtx[i * cols + c] -= s * v[(size_t)i];
            }
        };
        apply(q, n, j);
        apply(rhs, k, 0);
    }
    auto x = newM(n, k);
    for (int64_t c = 0; c < k; c++)
        for (int64_t i = n - 1; i >= 0; i--) {
            double s = rhs[i * k + c];
            for (int64_t j = i + 1; j < n; j++) s -= q[i * n + j] * x->d[j * k + c];
            x->d[i * k + c] = s / q[i * n + i];
        }
    return x;
}
int64_t rank(const M* a) {
    std::vector<double> d = a->d;
    int64_t r = 0, rows = a->r, cols = a->c;
    double scale = 0;
    for (double x : d) scale = std::max(scale, std::fabs(x));
    double eps = 1e-10 * std::max(1.0, scale);
    for (int64_t c = 0; c < cols && r < rows; c++) {
        int64_t p = r;
        for (int64_t i = r + 1; i < rows; i++) if (std::fabs(d[i * cols + c]) > std::fabs(d[p * cols + c])) p = i;
        if (std::fabs(d[p * cols + c]) <= eps) continue;
        for (int64_t j = 0; j < cols; j++) std::swap(d[r * cols + j], d[p * cols + j]);
        for (int64_t i = r + 1; i < rows; i++) {
            double f = d[i * cols + c] / d[r * cols + c];
            for (int64_t j = c; j < cols; j++) d[i * cols + j] -= f * d[r * cols + j];
        }
        r++;
    }
    return r;
}
// Wartości i wektory własne macierzy symetrycznej (metoda Jacobiego).
void eigSym(Interp& I, const M* a, std::vector<double>& vals, std::shared_ptr<M>& vecs) {
    if (a->r != a->c) I.raise("ValueError", "eig: macierz musi być kwadratowa");
    int64_t n = a->r;
    for (int64_t i = 0; i < n; i++)
        for (int64_t j = 0; j < i; j++)
            if (std::fabs(a->d[i * n + j] - a->d[j * n + i]) > 1e-9 * (1 + std::fabs(a->d[i * n + j])))
                I.raise("NotImplementedError", "eig: w tej wersji tylko dla macierzy symetrycznych");
    std::vector<double> A = a->d;
    vecs = eye(n);
    auto& Vm = vecs->d;
    for (int sweep = 0; sweep < 100; sweep++) {
        double off = 0;
        for (int64_t i = 0; i < n; i++) for (int64_t j = i + 1; j < n; j++) off += A[i * n + j] * A[i * n + j];
        if (off < 1e-22) break;
        for (int64_t p = 0; p < n; p++)
            for (int64_t q = p + 1; q < n; q++) {
                double apq = A[p * n + q];
                if (std::fabs(apq) < 1e-300) continue;
                double theta = (A[q * n + q] - A[p * n + p]) / (2 * apq);
                double t = (theta >= 0 ? 1 : -1) / (std::fabs(theta) + std::sqrt(theta * theta + 1));
                double c = 1 / std::sqrt(t * t + 1), s = t * c;
                for (int64_t k = 0; k < n; k++) {
                    double akp = A[k * n + p], akq = A[k * n + q];
                    A[k * n + p] = c * akp - s * akq;
                    A[k * n + q] = s * akp + c * akq;
                }
                for (int64_t k = 0; k < n; k++) {
                    double apk = A[p * n + k], aqk = A[q * n + k];
                    A[p * n + k] = c * apk - s * aqk;
                    A[q * n + k] = s * apk + c * aqk;
                }
                for (int64_t k = 0; k < n; k++) {
                    double vkp = Vm[k * n + p], vkq = Vm[k * n + q];
                    Vm[k * n + p] = c * vkp - s * vkq;
                    Vm[k * n + q] = s * vkp + c * vkq;
                }
            }
    }
    // sortowanie rosnąco (jak eig w MATLAB dla macierzy symetrycznych)
    std::vector<int64_t> idx((size_t)n);
    std::iota(idx.begin(), idx.end(), 0);
    std::sort(idx.begin(), idx.end(), [&](int64_t x, int64_t y) { return A[x * n + x] < A[y * n + y]; });
    vals.clear();
    auto sorted = newM(n, n);
    for (int64_t k = 0; k < n; k++) {
        vals.push_back(A[idx[(size_t)k] * n + idx[(size_t)k]]);
        for (int64_t i = 0; i < n; i++) sorted->d[i * n + k] = Vm[i * n + idx[(size_t)k]];
    }
    vecs = sorted;
}

// ---------------------------------------------------------------- tekst
std::string num(double x) {
    if (x == 0) return "0";
    if (x == std::floor(x) && std::fabs(x) < 1e15) return std::to_string((int64_t)x);
    char b[32];
    std::snprintf(b, sizeof b, "%.6g", x);
    return b;
}

}   // namespace

std::string matrixRepr(Interp& I, const Value& v) {
    const M* m = mat(v);
    (void)I;
    if (m->r == 0 || m->c == 0) return "mat[]";
    const int64_t maxR = 20, maxC = 12;
    std::vector<std::vector<std::string>> cells;
    std::vector<size_t> width((size_t)std::min(m->c, maxC + 1), 0);
    for (int64_t i = 0; i < m->r; i++) {
        if (i == maxR && m->r > maxR + 1) { i = m->r - 1; cells.push_back({}); }
        std::vector<std::string> row;
        for (int64_t j = 0; j < m->c; j++) {
            if (j == maxC && m->c > maxC + 1) { row.push_back("..."); j = m->c - 1; }
            size_t k = (size_t)(i * m->c + j);
            std::string s;
            if (m->isBool) s = m->d[k] != 0 ? "true" : "false";
            else if (cplx(m) && m->im[k] != 0) {   // 1+2i, -3i
                double re = m->d[k], im = m->im[k];
                s = re == 0 ? num(im) + "i" : num(re) + (im < 0 || std::signbit(im) ? "-" : "+") + num(std::fabs(im)) + "i";
            } else s = num(m->d[k]);
            row.push_back(s);
        }
        for (size_t k = 0; k < row.size() && k < width.size(); k++) width[k] = std::max(width[k], row[k].size());
        cells.push_back(row);
    }
    std::string o = "mat[";
    for (size_t i = 0; i < cells.size(); i++) {
        if (i) o += ";\n    ";
        if (cells[i].empty()) { o += "..."; continue; }
        for (size_t k = 0; k < cells[i].size(); k++) {
            if (k) o += ", ";
            std::string s = cells[i][k];
            if (cells.size() > 1 && k < width.size()) o += std::string(width[k] - s.size(), ' ');
            o += s;
        }
    }
    return o + "]";
}

// mat[a, b; c, d] — wiersze z elementów (liczby lub macierze sklejane poziomo), sklejane pionowo
Value matrixLiteral(Interp& I, const std::vector<std::vector<Value>>& rows) {
    std::vector<std::shared_ptr<M>> blocks;
    for (auto& row : rows) {
        std::vector<std::shared_ptr<M>> parts;
        for (auto& x : row) parts.push_back(toMC(I, x, "mat[...]"));
        int64_t r = -1, c = 0;
        bool anyC = false;
        for (auto& p : parts) {
            if (p->r == 0 && p->c == 0) continue;
            if (r >= 0 && p->r != r) I.raise("ValueError", "mat[...]: sklejane poziomo elementy mają różną liczbę wierszy");
            r = p->r;
            c += p->c;
            anyC |= cplx(p.get());
        }
        if (r < 0) continue;
        auto out = newM(r, c);
        if (anyC) makeC(out.get());
        int64_t off = 0;
        for (auto& p : parts) {
            if (p->r == 0 && p->c == 0) continue;
            for (int64_t i = 0; i < r; i++)
                for (int64_t j = 0; j < p->c; j++) {
                    out->d[i * c + off + j] = p->d[i * p->c + j];
                    if (anyC) out->im[i * c + off + j] = cplx(p.get()) ? p->im[i * p->c + j] : 0;
                }
            off += p->c;
        }
        blocks.push_back(out);
    }
    if (blocks.empty()) return V(newM(0, 0));
    int64_t c = blocks[0]->c, r = 0;
    bool anyC = false;
    for (auto& b : blocks) {
        if (b->c != c) I.raise("ValueError", "mat[...]: wiersze mają różną liczbę kolumn (" + std::to_string(c) + " i " + std::to_string(b->c) + ")");
        r += b->r;
        anyC |= cplx(b.get());
    }
    auto out = newM(r, c);
    if (anyC) makeC(out.get());
    int64_t off = 0;
    for (auto& b : blocks) {
        std::copy(b->d.begin(), b->d.end(), out->d.begin() + off);
        if (anyC) { if (cplx(b.get())) std::copy(b->im.begin(), b->im.end(), out->im.begin() + off); }
        off += (int64_t)b->d.size();
    }
    return V(out);
}

bool matrixTruthy(const Value& v) {
    const M* m = mat(v);
    if (m->d.empty()) return false;
    for (size_t i = 0; i < m->d.size(); i++) {
        double x = m->d[i], y = cplx(m) ? m->im[i] : 0;
        if ((x == 0 && y == 0) || std::isnan(x) || std::isnan(y)) return false;
    }
    return true;
}

namespace {
// operatory, gdy choć jeden argument jest zespolony (macierz zespolona albo liczba zespolona)
bool cmatBinop(Interp& I, int op, const Value& a, const Value& b, Value& out) {
    auto conv = [&](const Value& v) -> std::shared_ptr<M> {
        if (isM(v) || v.isNum() || isKind(v, Kind::Complex) || isKind(v, Kind::List) || isKind(v, Kind::Tuple)) return toMC(I, v, opName(op));
        return nullptr;
    };
    auto A = conv(a), B = conv(b);
    if (!A || !B) return false;
    auto scalar = [](const Value& v) { return !isM(v) && (v.isNum() || isKind(v, Kind::Complex)); };
    bool scalarA = scalar(a), scalarB = scalar(b);
    auto elem = [&](const char* n, std::function<Cx(Cx, Cx)> f) { out = V(cbroadcast(I, A.get(), B.get(), n, f)); return true; };
    auto cmp = [&](const char* n, bool eq) {
        auto r = cbroadcast(I, A.get(), B.get(), n, [eq](Cx x, Cx y) { return Cx((x == y) == eq ? 1.0 : 0.0, 0); });
        r->isBool = true;
        out = V(r);
        return true;
    };
    switch (op) {
        case OP_ADD: return elem("+", [](Cx x, Cx y) { return x + y; });
        case OP_SUB: return elem("-", [](Cx x, Cx y) { return x - y; });
        case OP_EMUL: return elem(".*", [](Cx x, Cx y) { return x * y; });
        case OP_EDIV: return elem("./", [](Cx x, Cx y) { return x / y; });
        case OP_EPOW: return elem(".^", [](Cx x, Cx y) { return std::pow(x, y); });
        case OP_MUL:
            if (scalarA || scalarB) return elem("*", [](Cx x, Cx y) { return x * y; });
            out = V(cmatmul(I, A.get(), B.get()));
            return true;
        case OP_MATMUL: out = V(cmatmul(I, A.get(), B.get())); return true;
        case OP_DIV:
            if (scalarB) return elem("/", [](Cx x, Cx y) { return x / y; });
            I.raise("NotImplementedError", "dzielenie macierzowe macierzy zespolonych (A / B): planowane — element po elemencie: './'");
        case OP_POW: {
            if (!isM(a) || !b.isInt() || b.i < 0) I.raise("NotImplementedError", "potęga macierzy zespolonej: tylko wykładnik całkowity >= 0 (element po elemencie: '.^')");
            if (A->r != A->c) I.raise("ValueError", "potęga macierzy wymaga macierzy kwadratowej (element po elemencie: '.^')");
            auto res = eye(A->r);
            auto base = A;
            for (int64_t n = b.i; n > 0; n >>= 1) {
                if (n & 1) res = cmatmul(I, res.get(), base.get());
                base = cmatmul(I, base.get(), base.get());
            }
            out = V(res);
            return true;
        }
        case OP_EQ: return cmp("==", true);
        case OP_NE: return cmp("!=", false);
        case OP_LT: case OP_LE: case OP_GT: case OP_GE:
            I.raise("TypeError", std::string("operator '") + opName(op) + "' nie jest określony dla liczb zespolonych (porównaj abs(A) albo real(A))");
        default:
            I.raise("TypeError", std::string("operator '") + opName(op) + "' nie jest obsługiwany dla macierzy zespolonych");
    }
}
}   // namespace

bool matrixBinop(Interp& I, int op, const Value& a, const Value& b, Value& out) {
    bool am = isM(a), bm = isM(b);
    if ((am && cplx(mat(a))) || (bm && cplx(mat(b))) || isKind(a, Kind::Complex) || isKind(b, Kind::Complex)) return cmatBinop(I, op, a, b, out);
    auto other = [&](const Value& v) -> std::shared_ptr<M> {
        if (isM(v)) return nullptr;
        if (v.isNum() || isKind(v, Kind::List) || isKind(v, Kind::Tuple)) return toM(I, v, opName(op));
        return nullptr;
    };
    std::shared_ptr<M> ta, tb;
    const M* A = am ? mat(a) : nullptr;
    const M* B = bm ? mat(b) : nullptr;
    if (!A) { ta = other(a); if (!ta) return false; A = ta.get(); }
    if (!B) { tb = other(b); if (!tb) return false; B = tb.get(); }
    bool scalarA = !am && a.isNum(), scalarB = !bm && b.isNum();
    auto elem = [&](const char* n, std::function<double(double, double)> f, bool boolean = false) {
        auto r = broadcast(I, A, B, n, f);
        r->isBool = boolean;
        out = V(r);
        return true;
    };
    switch (op) {
        case OP_ADD: return elem("+", [](double x, double y) { return x + y; });
        case OP_SUB: return elem("-", [](double x, double y) { return x - y; });
        case OP_EMUL: return elem(".*", [](double x, double y) { return x * y; });
        case OP_EDIV: return elem("./", [](double x, double y) { return x / y; });
        case OP_EPOW: return elem(".^", [](double x, double y) { return std::pow(x, y); });
        case OP_MOD: return elem("%", [](double x, double y) { double m = std::fmod(x, y); return (m != 0 && ((m < 0) != (y < 0))) ? m + y : m; });
        case OP_MUL:
            if (scalarA || scalarB) return elem("*", [](double x, double y) { return x * y; });
            out = V(matmul(I, A, B));
            return true;
        case OP_MATMUL:
            out = V(matmul(I, A, B));
            return true;
        case OP_DIV:
            if (scalarB) return elem("/", [](double x, double y) { return x / y; });
            if (scalarA) return elem("/", [](double x, double y) { return x / y; });
            {   // A / B = A * inv(B) (jak mrdivide w MATLAB)
                auto bi = inv(I, B);
                out = V(matmul(I, A, bi.get()));
                return true;
            }
        case OP_POW: {
            if (!am || !scalarB) {
                if (scalarA) I.raise("TypeError", "skalar ^ macierz nie jest obsługiwane (element po elemencie: '.^')");
                I.raise("TypeError", "potęga macierzy wymaga wykładnika liczbowego (element po elemencie: '.^')");
            }
            if (A->r != A->c) I.raise("ValueError", "potęga macierzy wymaga macierzy kwadratowej (element po elemencie: '.^')");
            double e = b.num();
            if (e != std::floor(e)) I.raise("NotImplementedError", "potęga macierzy z wykładnikiem niecałkowitym (np. sqrtm): planowane");
            int64_t n = (int64_t)std::fabs(e);
            auto res = eye(A->r);
            auto base = newM(A->r, A->c);
            base->d = A->d;
            while (n > 0) {
                if (n & 1) res = matmul(I, res.get(), base.get());
                base = matmul(I, base.get(), base.get());
                n >>= 1;
            }
            if (e < 0) res = inv(I, res.get());
            out = V(res);
            return true;
        }
        case OP_EQ: return elem("==", [](double x, double y) { return (double)(x == y); }, true);
        case OP_NE: return elem("!=", [](double x, double y) { return (double)(x != y); }, true);
        case OP_LT: return elem("<", [](double x, double y) { return (double)(x < y); }, true);
        case OP_LE: return elem("<=", [](double x, double y) { return (double)(x <= y); }, true);
        case OP_GT: return elem(">", [](double x, double y) { return (double)(x > y); }, true);
        case OP_GE: return elem(">=", [](double x, double y) { return (double)(x >= y); }, true);
        case OP_BAND: return elem("&", [](double x, double y) { return (double)(x != 0 && y != 0); }, true);
        case OP_BOR: return elem("|", [](double x, double y) { return (double)(x != 0 || y != 0); }, true);
        default: return false;
    }
}

Value matrixUnop(Interp& I, int op, const Value& a) {
    const M* m = mat(a);
    auto r = newM(m->r, m->c);
    if (cplx(m) && op == OP_INV) I.raise("TypeError", "operator '~' nie jest określony dla macierzy zespolonych");
    r->im = m->im;
    if (op == OP_NEG) { for (size_t i = 0; i < m->d.size(); i++) r->d[i] = -m->d[i]; for (double& y : r->im) y = -y; }
    else if (op == OP_POS) r->d = m->d;
    else if (op == OP_INV) { for (size_t i = 0; i < m->d.size(); i++) r->d[i] = m->d[i] == 0; r->isBool = true; }   // ~maska
    else I.raise("TypeError", "nieobsługiwany operator dla macierzy");
    return V(r);
}

Value matrixMap(Interp& I, const Value& v, double (*f)(double)) {
    const M* m = mat(v);
    if (cplx(m)) noComplex(I, "funkcja elementowa");
    auto r = newM(m->r, m->c);
    for (size_t i = 0; i < m->d.size(); i++) r->d[i] = f(m->d[i]);
    return V(r);
}

namespace {

// ---------------------------------------------------------------- indeksowanie
struct Sel { std::vector<int64_t> idx; bool scalar = false; };
Sel selector(Interp& I, const Value& k, int64_t n, const char* axis) {
    Sel s;
    if (k.isInt() || k.isBool()) {
        int64_t i = k.isInt() ? k.i : k.b;
        if (i < 0) i += n;
        if (i < 0 || i >= n) I.raise("IndexError", std::string("indeks ") + axis + " poza zakresem (" + std::to_string(n) + ")");
        s.idx.push_back(i);
        s.scalar = true;
        return s;
    }
    if (isKind(k, Kind::Slice)) {
        auto* sl = as<SliceObj>(k);
        int64_t step = sl->step.isNone() ? 1 : sl->step.i;
        if (step == 0) I.raise("ValueError", "krok wycinka nie może być zerem");
        auto norm = [&](const Value& v, int64_t def) {
            if (v.isNone()) return def;
            int64_t x = v.i;
            if (x < 0) x += n;
            return std::clamp<int64_t>(x, step > 0 ? 0 : -1, step > 0 ? n : n - 1);
        };
        int64_t lo = norm(sl->lo, step > 0 ? 0 : n - 1), hi = norm(sl->hi, step > 0 ? n : -1);
        if (step > 0) for (int64_t i = lo; i < hi; i += step) s.idx.push_back(i);
        else for (int64_t i = lo; i > hi; i += step) s.idx.push_back(i);
        return s;
    }
    if (isKind(k, Kind::List) || isKind(k, Kind::Range) || isKind(k, Kind::Tuple) || isM(k)) {
        auto items = isM(k) ? std::vector<Value>() : I.toVector(k);
        if (isM(k)) for (double x : mat(k)->d) items.push_back(Value::integer((int64_t)x));
        for (auto& x : items) {
            Sel one = selector(I, x, n, axis);
            s.idx.push_back(one.idx[0]);
        }
        return s;
    }
    I.raise("TypeError", "indeks macierzy musi być liczbą całkowitą, wycinkiem lub listą, nie '" + I.typeName(k) + "'");
}

}   // namespace

Value matrixGetItem(Interp& I, const Value& v, const Value& key) {
    const M* m = mat(v);
    // wynik r x c z elementów o podanych indeksach liniowych (z częściami urojonymi macierzy zespolonej)
    auto build = [&](int64_t r, int64_t c, const std::vector<int64_t>& src) {
        auto o = newM(r, c);
        for (size_t i = 0; i < src.size(); i++) o->d[i] = m->d[(size_t)src[i]];
        if (cplx(m)) {
            o->im.resize(src.size());
            for (size_t i = 0; i < src.size(); i++) o->im[i] = m->im[(size_t)src[i]];
            normC(o.get());
        }
        o->isBool = m->isBool;
        return V(o);
    };
    auto elem = [&](int64_t i, bool asBool) {
        if (cplx(m)) return scalarC(m->d[(size_t)i], m->im[(size_t)i]);
        return asBool && m->isBool ? Value::boolean(m->d[(size_t)i] != 0) : Value::flt(m->d[(size_t)i]);
    };
    // maska logiczna: A[A > 0] -> wektor kolumnowy wybranych elementów
    if (isM(key) && mat(key)->isBool) {
        const M* k = mat(key);
        if (k->r != m->r || k->c != m->c) I.raise("IndexError", "maska logiczna ma inne wymiary niż macierz");
        std::vector<int64_t> sel;
        for (size_t i = 0; i < m->d.size(); i++) if (k->d[i] != 0) sel.push_back((int64_t)i);
        Value r = build((int64_t)sel.size(), 1, sel);
        mat(r)->isBool = false;
        return r;
    }
    if (isKind(key, Kind::Tuple)) {
        auto& ks = as<TupleObj>(key)->items;
        if (ks.size() != 2) I.raise("IndexError", "macierz ma 2 wymiary, podano " + std::to_string(ks.size()) + " indeksów");
        Sel rs = selector(I, ks[0], m->r, "wiersza"), cs = selector(I, ks[1], m->c, "kolumny");
        if (rs.scalar && cs.scalar) return elem(rs.idx[0] * m->c + cs.idx[0], false);
        std::vector<int64_t> src;
        for (int64_t i : rs.idx) for (int64_t j : cs.idx) src.push_back(i * m->c + j);
        return build((int64_t)rs.idx.size(), (int64_t)cs.idx.size(), src);
    }
    // jeden indeks: wektor -> element (indeks liniowy); macierz 2D -> wiersz
    bool vec = m->r == 1 || m->c == 1;
    if (vec) {
        Sel s = selector(I, key, (int64_t)m->d.size(), "elementu");
        if (s.scalar) return elem(s.idx[0], true);
        int64_t n = (int64_t)s.idx.size();
        return m->r == 1 ? build(1, n, s.idx) : build(n, 1, s.idx);
    }
    Sel s = selector(I, key, m->r, "wiersza");
    std::vector<int64_t> src;
    for (int64_t i : s.idx) for (int64_t j = 0; j < m->c; j++) src.push_back(i * m->c + j);
    return build((int64_t)s.idx.size(), m->c, src);
}

void matrixSetItem(Interp& I, const Value& v, const Value& key, const Value& val) {
    M* m = mat(v);
    std::vector<int64_t> targets;   // indeksy liniowe
    int64_t tr = 0, tc = 0;          // kształt celu (dla przypisania macierzy)
    if (isM(key) && mat(key)->isBool) {
        const M* k = mat(key);
        if (k->r != m->r || k->c != m->c) I.raise("IndexError", "maska logiczna ma inne wymiary niż macierz");
        for (size_t i = 0; i < m->d.size(); i++) if (k->d[i] != 0) targets.push_back((int64_t)i);
        tr = (int64_t)targets.size();
        tc = 1;
    } else if (isKind(key, Kind::Tuple)) {
        auto& ks = as<TupleObj>(key)->items;
        if (ks.size() != 2) I.raise("IndexError", "macierz ma 2 wymiary");
        Sel rs = selector(I, ks[0], m->r, "wiersza"), cs = selector(I, ks[1], m->c, "kolumny");
        for (int64_t i : rs.idx) for (int64_t j : cs.idx) targets.push_back(i * m->c + j);
        tr = (int64_t)rs.idx.size();
        tc = (int64_t)cs.idx.size();
    } else if (m->r == 1 || m->c == 1) {
        Sel s = selector(I, key, (int64_t)m->d.size(), "elementu");
        targets = s.idx;
        tr = m->r == 1 ? 1 : (int64_t)s.idx.size();
        tc = m->r == 1 ? (int64_t)s.idx.size() : 1;
    } else {
        Sel s = selector(I, key, m->r, "wiersza");
        for (int64_t i : s.idx) for (int64_t j = 0; j < m->c; j++) targets.push_back(i * m->c + j);
        tr = (int64_t)s.idx.size();
        tc = m->c;
    }
    if (val.isNum() && !cplx(m)) { for (int64_t t : targets) m->d[t] = val.num(); return; }
    auto src = toMC(I, val, "przypisanie do macierzy");
    if (cplx(src.get())) {
        if (m->isBool) I.raise("TypeError", "przypisanie liczby zespolonej do maski logicznej");
        makeC(m);   // A[0] = 1i zmienia macierz rzeczywistą w zespoloną
    }
    auto put = [&](int64_t t, size_t s) {
        m->d[(size_t)t] = src->d[s];
        if (cplx(m)) m->im[(size_t)t] = cplx(src.get()) ? src->im[s] : 0;
    };
    if ((int64_t)src->d.size() == 1) for (int64_t t : targets) put(t, 0);
    else {
        if ((int64_t)src->d.size() != (int64_t)targets.size())
            I.raise("ValueError", "przypisanie: kształt " + shapeStr(src.get()) + " nie pasuje do wybranego fragmentu " +
                                  std::to_string(tr) + "x" + std::to_string(tc));
        for (size_t i = 0; i < targets.size(); i++) put(targets[i], i);
    }
    normC(m);
}

std::vector<Value> matrixIterate(const Value& v) {
    const M* m = mat(v);
    std::vector<Value> out;
    if (m->r == 1 || m->c == 1) {
        for (size_t k = 0; k < m->d.size(); k++)
            out.push_back(cplx(m) ? scalarC(m->d[k], m->im[k]) : m->isBool ? Value::boolean(m->d[k] != 0) : Value::flt(m->d[k]));
        return out;
    }
    for (int64_t i = 0; i < m->r; i++) {
        auto r = newM(1, m->c);
        std::copy(m->d.begin() + i * m->c, m->d.begin() + (i + 1) * m->c, r->d.begin());
        if (cplx(m)) { r->im.assign(m->im.begin() + i * m->c, m->im.begin() + (i + 1) * m->c); normC(r.get()); }
        out.push_back(V(r));
    }
    return out;
}

int64_t matrixLength(const Value& v) {
    const M* m = mat(v);
    return (m->r == 1 || m->c == 1) ? (int64_t)m->d.size() : m->r;
}

namespace {

// ---------------------------------------------------------------- redukcje po osi
// sum / prod / mean macierzy zespolonej (pozostałe redukcje wymagają porządku liczb — brak dla zespolonych)
Value creduce(Interp& I, const M* m, const Value& ax, const std::string& name) {
    std::function<Cx(const std::vector<Cx>&)> f;
    auto sum = [](const std::vector<Cx>& v) { Cx s = 0; for (auto& x : v) s += x; return s; };
    if (name == "sum") f = sum;
    else if (name == "prod") f = [](const std::vector<Cx>& v) { Cx s = 1; for (auto& x : v) s *= x; return s; };
    else if (name == "mean") f = [sum](const std::vector<Cx>& v) { return v.empty() ? Cx(NAN, 0) : sum(v) / (double)v.size(); };
    else noComplex(I, name + "()");
    if (ax.isNone()) {
        if (m->d.empty()) I.raise("ValueError", name + "(): pusta macierz");
        std::vector<Cx> all;
        for (size_t i = 0; i < m->d.size(); i++) all.push_back(cAt(m, i));
        Cx z = f(all);
        return scalarC(z.real(), z.imag());
    }
    if (!ax.isInt() || (ax.i != 0 && ax.i != 1)) I.raise("ValueError", name + "(): axis musi być 0 (kolumny) albo 1 (wiersze)");
    int64_t outer = ax.i == 0 ? m->c : m->r, inner = ax.i == 0 ? m->r : m->c;
    auto r = ax.i == 0 ? newM(1, m->c) : newM(m->r, 1);
    makeC(r.get());
    for (int64_t o = 0; o < outer; o++) {
        std::vector<Cx> v;
        for (int64_t k = 0; k < inner; k++) v.push_back(cAt(m, (size_t)(ax.i == 0 ? k * m->c + o : o * m->c + k)));
        Cx z = f(v);
        r->d[(size_t)o] = z.real();
        r->im[(size_t)o] = z.imag();
    }
    normC(r.get());
    return V(r);
}

Value reduce(Interp& I, const Value& self, Args& a, const char* name, const std::function<double(const std::vector<double>&)>& f) {
    const M* m = mat(self);
    Value ax = a.pos.empty() ? (a.getKw(intern("axis")) ? *a.getKw(intern("axis")) : Value()) : a.pos[0];
    if (cplx(m)) return creduce(I, m, ax, name);
    if (ax.isNone()) {
        if (m->d.empty()) I.raise("ValueError", std::string(name) + "(): pusta macierz");
        return Value::flt(f(m->d));
    }
    if (!ax.isInt() || (ax.i != 0 && ax.i != 1)) I.raise("ValueError", std::string(name) + "(): axis musi być 0 (kolumny) albo 1 (wiersze)");
    if (ax.i == 0) {
        auto r = newM(1, m->c);
        for (int64_t j = 0; j < m->c; j++) {
            std::vector<double> col;
            for (int64_t i = 0; i < m->r; i++) col.push_back(m->d[i * m->c + j]);
            r->d[j] = f(col);
        }
        return V(r);
    }
    auto r = newM(m->r, 1);
    for (int64_t i = 0; i < m->r; i++) r->d[i] = f(std::vector<double>(m->d.begin() + i * m->c, m->d.begin() + (i + 1) * m->c));
    return V(r);
}
double fSum(const std::vector<double>& v) { double s = 0; for (double x : v) s += x; return s; }
double fProd(const std::vector<double>& v) { double s = 1; for (double x : v) s *= x; return s; }
double fMean(const std::vector<double>& v) { return v.empty() ? NAN : fSum(v) / (double)v.size(); }
double fMin(const std::vector<double>& v) { return v.empty() ? NAN : *std::min_element(v.begin(), v.end()); }
double fMax(const std::vector<double>& v) { return v.empty() ? NAN : *std::max_element(v.begin(), v.end()); }
double fVar(const std::vector<double>& v) {   // jak MATLAB var: dzielnik n-1
    if (v.size() < 2) return 0;
    double m = fMean(v), s = 0;
    for (double x : v) s += (x - m) * (x - m);
    return s / (double)(v.size() - 1);
}
double fStd(const std::vector<double>& v) { return std::sqrt(fVar(v)); }
double fMedian(const std::vector<double>& v) {
    if (v.empty()) return NAN;
    std::vector<double> s = v;
    std::sort(s.begin(), s.end());
    size_t n = s.size();
    return n % 2 ? s[n / 2] : (s[n / 2 - 1] + s[n / 2]) / 2;
}
double fArgmax(const std::vector<double>& v) { return (double)(std::max_element(v.begin(), v.end()) - v.begin()); }
double fArgmin(const std::vector<double>& v) { return (double)(std::min_element(v.begin(), v.end()) - v.begin()); }
double fAny(const std::vector<double>& v) { for (double x : v) if (x != 0) return 1; return 0; }
double fAll(const std::vector<double>& v) { for (double x : v) if (x == 0) return 0; return 1; }

#define MMETHOD(name) Value name(Interp& I, Value self, Args& a)
MMETHOD(mSum) { return reduce(I, self, a, "sum", fSum); }
MMETHOD(mProd) { return reduce(I, self, a, "prod", fProd); }
MMETHOD(mMean) { return reduce(I, self, a, "mean", fMean); }
MMETHOD(mMin) { return reduce(I, self, a, "min", fMin); }
MMETHOD(mMax) { return reduce(I, self, a, "max", fMax); }
MMETHOD(mStd) { return reduce(I, self, a, "std", fStd); }
MMETHOD(mVar) { return reduce(I, self, a, "var", fVar); }
MMETHOD(mMedian) { return reduce(I, self, a, "median", fMedian); }
MMETHOD(mArgmax) { Value r = reduce(I, self, a, "argmax", fArgmax); return r.isFloat() ? Value::integer((int64_t)r.f) : r; }
MMETHOD(mArgmin) { Value r = reduce(I, self, a, "argmin", fArgmin); return r.isFloat() ? Value::integer((int64_t)r.f) : r; }
MMETHOD(mAny) { Value r = reduce(I, self, a, "any", fAny); if (r.isFloat()) return Value::boolean(r.f != 0); mat(r)->isBool = true; return r; }
MMETHOD(mAll) { Value r = reduce(I, self, a, "all", fAll); if (r.isFloat()) return Value::boolean(r.f != 0); mat(r)->isBool = true; return r; }
MMETHOD(mCumsum) {
    const M* m = mat(self);
    if (cplx(m)) noComplex(I, "cumsum()");
    auto r = newM(m->r, m->c);
    Value ax = a.pos.empty() ? Value() : a.pos[0];
    if (ax.isNone() || (m->r == 1 || m->c == 1)) {
        double s = 0;
        for (size_t i = 0; i < m->d.size(); i++) r->d[i] = s += m->d[i];
    } else if (ax.i == 0) {
        for (int64_t j = 0; j < m->c; j++) { double s = 0; for (int64_t i = 0; i < m->r; i++) r->d[i * m->c + j] = s += m->d[i * m->c + j]; }
    } else {
        for (int64_t i = 0; i < m->r; i++) { double s = 0; for (int64_t j = 0; j < m->c; j++) r->d[i * m->c + j] = s += m->d[i * m->c + j]; }
    }
    (void)I;
    return V(r);
}
MMETHOD(mReshape) {
    const M* m = mat(self);
    argCount(I, a, 2, 2, "reshape");
    int64_t r = argInt(I, a, 0, "reshape"), c = argInt(I, a, 1, "reshape");
    if (r == -1) r = (int64_t)m->d.size() / std::max<int64_t>(1, c);
    if (c == -1) c = (int64_t)m->d.size() / std::max<int64_t>(1, r);
    if (r * c != (int64_t)m->d.size()) I.raise("ValueError", "reshape: nie można zmienić " + shapeStr(m) + " na " + std::to_string(r) + "x" + std::to_string(c));
    auto o = newM(r, c);
    o->d = m->d;
    o->im = m->im;
    return V(o);
}
MMETHOD(mFlatten) { const M* m = mat(self); auto o = newM(1, (int64_t)m->d.size()); o->d = m->d; o->im = m->im; (void)I; (void)a; return V(o); }
MMETHOD(mToList) {
    const M* m = mat(self);
    (void)I; (void)a;
    auto cell = [&](size_t k) { return cplx(m) ? scalarC(m->d[k], m->im[k]) : m->isBool ? Value::boolean(m->d[k] != 0) : Value::flt(m->d[k]); };
    if (m->r == 1 || m->c == 1) { std::vector<Value> v; for (size_t k = 0; k < m->d.size(); k++) v.push_back(cell(k)); return mkList(v); }
    std::vector<Value> rows;
    for (int64_t i = 0; i < m->r; i++) {
        std::vector<Value> row;
        for (int64_t j = 0; j < m->c; j++) row.push_back(cell((size_t)(i * m->c + j)));
        rows.push_back(mkList(row));
    }
    return mkList(rows);
}
MMETHOD(mCopy) { const M* m = mat(self); auto o = newM(m->r, m->c); o->d = m->d; o->im = m->im; o->isBool = m->isBool; (void)I; (void)a; return V(o); }
// transpozycja; conj = true: sprzężona (A.H, A' — jak ' w MATLAB-ie)
Value transposed(const M* m, bool conj) {
    auto o = newM(m->c, m->r);
    if (cplx(m)) o->im.resize(m->im.size());
    for (int64_t i = 0; i < m->r; i++)
        for (int64_t j = 0; j < m->c; j++) {
            o->d[j * m->r + i] = m->d[i * m->c + j];
            if (cplx(m)) o->im[j * m->r + i] = conj ? -m->im[i * m->c + j] : m->im[i * m->c + j];
        }
    o->isBool = m->isBool;
    return V(o);
}
MMETHOD(mTranspose) { (void)I; (void)a; return transposed(mat(self), false); }
MMETHOD(mMap) {
    argCount(I, a, 1, 1, "map");
    const M* m = mat(self);
    if (cplx(m)) noComplex(I, "map()");
    auto o = newM(m->r, m->c);
    for (size_t i = 0; i < m->d.size(); i++) {
        Value r = I.call1(a.pos[0], Value::flt(m->d[i]));
        if (!r.isNum()) I.raise("TypeError", "map(): funkcja musi zwracać liczbę");
        o->d[i] = r.num();
    }
    return V(o);
}
MMETHOD(mSort) {
    const M* m = mat(self);
    if (cplx(m)) noComplex(I, "sort()");
    auto o = newM(m->r, m->c);
    o->d = m->d;
    if (m->r == 1 || m->c == 1 || a.pos.empty()) {
        if (!(m->r == 1 || m->c == 1)) { o = newM(1, (int64_t)m->d.size()); o->d = m->d; }
        std::sort(o->d.begin(), o->d.end());
    } else if (a.pos[0].isInt() && a.pos[0].i == 0) {
        for (int64_t j = 0; j < m->c; j++) {
            std::vector<double> col;
            for (int64_t i = 0; i < m->r; i++) col.push_back(m->d[i * m->c + j]);
            std::sort(col.begin(), col.end());
            for (int64_t i = 0; i < m->r; i++) o->d[i * m->c + j] = col[(size_t)i];
        }
    } else {
        for (int64_t i = 0; i < m->r; i++) std::sort(o->d.begin() + i * m->c, o->d.begin() + (i + 1) * m->c);
    }
    (void)I;
    return V(o);
}

const std::pair<const char*, NativeFn> kMatrixMethods[] = {
    {"sum", mSum}, {"prod", mProd}, {"mean", mMean}, {"min", mMin}, {"max", mMax}, {"std", mStd}, {"var", mVar},
    {"median", mMedian}, {"argmax", mArgmax}, {"argmin", mArgmin}, {"any", mAny}, {"all", mAll}, {"cumsum", mCumsum},
    {"reshape", mReshape}, {"flatten", mFlatten}, {"to_list", mToList}, {"tolist", mToList}, {"copy", mCopy},
    {"transpose", mTranspose}, {"map", mMap}, {"sort", mSort},
};

}   // namespace

bool matrixMethod(int name, NativeFn& out) {
    for (auto& m : kMatrixMethods) if (intern(m.first) == name) { out = m.second; return true; }
    return numericMethod(name, out);
}

bool matrixAttr(Interp& I, const Value& v, int name, Value& out) {
    static int T = intern("T"), H = intern("H"), shape = intern("shape"), rows = intern("rows"), cols = intern("cols"),
               size = intern("size"), ndim = intern("ndim");
    const M* m = mat(v);
    Args none;
    if (name == T || name == H) { out = transposed(m, name == H); return true; }
    (void)none;
    if (name == shape) { out = mkTuple({Value::integer(m->r), Value::integer(m->c)}); return true; }
    if (name == rows) { out = Value::integer(m->r); return true; }
    if (name == cols) { out = Value::integer(m->c); return true; }
    if (name == size) { out = Value::integer((int64_t)m->d.size()); return true; }
    if (name == ndim) { out = Value::integer(2); return true; }
    return false;
}

bool matrixEquals(const Value& a, const Value& b) {
    if (!isM(a) || !isM(b)) return false;
    const M* x = mat(a);
    const M* y = mat(b);
    if (x->r != y->r || x->c != y->c || x->d != y->d) return false;
    for (size_t i = 0; i < x->d.size(); i++) if (cAt(x, i).imag() != cAt(y, i).imag()) return false;
    return true;
}

bool matrixIsComplex(const Value& v) { return isM(v) && cplx(mat(v)); }

Value matrixPart(Interp& I, const Value& v, char which) {
    const M* m = mat(v);
    auto o = newM(m->r, m->c);
    for (size_t i = 0; i < m->d.size(); i++) {
        Cx z = cAt(m, i);
        switch (which) {
            case 'r': o->d[i] = z.real(); break;
            case 'i': o->d[i] = z.imag(); break;
            case 'a': o->d[i] = std::abs(z); break;
            case 'g': o->d[i] = std::arg(z); break;
            case 'c': o->d[i] = z.real(); break;
            default: I.raise("ValueError", "matrixPart: nieznana część");
        }
    }
    if (which == 'c' && cplx(m)) { o->im = m->im; for (double& y : o->im) y = -y; }
    return V(o);
}

Value matrixComplex(Interp& I, const Value& re, const Value& im) {
    auto a = toM(I, re, "complex()"), b = toM(I, im, "complex()");
    // cbroadcast normalizuje: complex(A, 0) daje macierz rzeczywistą (w Axiom nie ma "zespolonej z zerami")
    return V(cbroadcast(I, a.get(), b.get(), "complex()", [](Cx x, Cx y) { return Cx(x.real(), y.real()); }));
}

// ======================================================================= funkcje globalne
namespace {

std::shared_ptr<M> argM(Interp& I, const Args& a, size_t i, const char* fn) { return toM(I, a.pos.at(i), fn); }
void dims(Interp& I, const Args& a, const char* fn, int64_t& r, int64_t& c) {
    if (a.pos.empty()) I.raise("TypeError", std::string(fn) + "() wymaga wymiarów");
    std::string f = fn;
    bool shapeOnly = f == "zeros" || f == "ones" || f == "rand" || f == "randn" || f == "eye";
    if ((shapeOnly && a.pos.size() > 2) || (isKind(a.pos[0], Kind::Tuple) && as<TupleObj>(a.pos[0])->items.size() > 2))
        I.raise("NotImplementedError", f + "(): tablice o więcej niż 2 wymiarach (tensory) nie są jeszcze obsługiwane — Matrix ma wiersze i kolumny");
    if (isKind(a.pos[0], Kind::Tuple)) {
        auto& t = as<TupleObj>(a.pos[0])->items;
        r = t.at(0).i;
        c = t.size() > 1 ? t[1].i : r;
        return;
    }
    r = argInt(I, a, 0, fn);
    c = a.pos.size() > 1 ? argInt(I, a, 1, fn) : r;
    if (r < 0 || c < 0) I.raise("ValueError", std::string(fn) + "(): wymiary nie mogą być ujemne");
}
Value fZeros(Interp& I, Value, Args& a) { int64_t r, c; dims(I, a, "zeros", r, c); return mkMatrix(r, c, 0); }
Value fOnes(Interp& I, Value, Args& a) { int64_t r, c; dims(I, a, "ones", r, c); return mkMatrix(r, c, 1); }
Value fFull(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "full");
    return mkMatrix(argInt(I, a, 0, "full"), argInt(I, a, 1, "full"), argNum(I, a, 2, "full"));
}
Value fEye(Interp& I, Value, Args& a) {
    int64_t r, c;
    dims(I, a, "eye", r, c);
    auto m = newM(r, c);
    for (int64_t i = 0; i < std::min(r, c); i++) m->d[i * c + i] = 1;
    return V(m);
}
Value fRand(Interp& I, Value, Args& a) {
    int64_t r = 1, c = 1;
    if (!a.pos.empty()) dims(I, a, "rand", r, c);
    auto m = newM(r, c);
    std::uniform_real_distribution<double> d(0, 1);
    for (auto& x : m->d) x = d(rng());
    return V(m);
}
Value fRandn(Interp& I, Value, Args& a) {
    int64_t r = 1, c = 1;
    if (!a.pos.empty()) dims(I, a, "randn", r, c);
    auto m = newM(r, c);
    std::normal_distribution<double> d(0, 1);
    for (auto& x : m->d) x = d(rng());
    return V(m);
}
Value fRandi(Interp& I, Value, Args& a) {   // randi(max, r, c) albo randi([lo, hi], r, c)
    if (a.pos.empty()) I.raise("TypeError", "randi() wymaga zakresu");
    int64_t lo = 1, hi;
    if (a.pos[0].isInt()) hi = a.pos[0].i;
    else { auto v = I.toVector(a.pos[0]); lo = v.at(0).i; hi = v.at(1).i; }
    int64_t r = a.pos.size() > 1 ? argInt(I, a, 1, "randi") : 1, c = a.pos.size() > 2 ? argInt(I, a, 2, "randi") : r;
    auto m = newM(r, c);
    std::uniform_int_distribution<int64_t> d(lo, hi);
    for (auto& x : m->d) x = (double)d(rng());
    return V(m);
}
Value fSeed(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "seed"); rng().seed((uint64_t)argInt(I, a, 0, "seed")); return Value(); }
Value fLinspace(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "linspace");
    double lo = argNum(I, a, 0, "linspace"), hi = argNum(I, a, 1, "linspace");
    int64_t n = a.pos.size() > 2 ? argInt(I, a, 2, "linspace") : 100;
    if (n < 0) I.raise("ValueError", "linspace(): liczba punktów nie może być ujemna");
    auto m = newM(1, n);
    for (int64_t i = 0; i < n; i++) m->d[i] = n == 1 ? hi : lo + (hi - lo) * (double)i / (double)(n - 1);
    if (n > 1) m->d[n - 1] = hi;
    return V(m);
}
Value fLogspace(Interp& I, Value, Args& a) {
    Value lin = fLinspace(I, Value(), a);
    for (auto& x : mat(lin)->d) x = std::pow(10.0, x);
    return lin;
}
Value fMat(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "mat"); return V(toMC(I, a.pos[0], "mat")); }
Value fDiag(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "diag");
    auto m = argM(I, a, 0, "diag");
    if (m->r == 1 || m->c == 1) {
        int64_t n = (int64_t)m->d.size();
        auto o = newM(n, n);
        for (int64_t i = 0; i < n; i++) o->d[i * n + i] = m->d[i];
        return V(o);
    }
    int64_t n = std::min(m->r, m->c);
    auto o = newM(n, 1);
    for (int64_t i = 0; i < n; i++) o->d[i] = m->d[i * m->c + i];
    return V(o);
}
Value fDet(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "det"); return Value::flt(det(I, argM(I, a, 0, "det").get())); }
Value fInv(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "inv"); return V(inv(I, argM(I, a, 0, "inv").get())); }
Value fSolve(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "solve");
    auto A = argM(I, a, 0, "solve"), b = argM(I, a, 1, "solve");
    if (b->r == 1 && b->c == A->r && A->r != 1) b = toM(I, mTranspose(I, V(b), a), "solve");   // wektor wierszowy -> kolumnowy
    if (A->r != A->c) return V(lstsq(I, A.get(), b.get()));
    return V(luSolve(I, luDecompose(I, A.get()), b.get()));
}
Value fLstsq(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "lstsq");
    auto A = argM(I, a, 0, "lstsq"), b = argM(I, a, 1, "lstsq");
    if (b->r == 1 && b->c == A->r) b = toM(I, mTranspose(I, V(b), a), "lstsq");
    return V(lstsq(I, A.get(), b.get()));
}
Value fTrace(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "trace");
    auto m = argM(I, a, 0, "trace");
    double s = 0;
    for (int64_t i = 0; i < std::min(m->r, m->c); i++) s += m->d[i * m->c + i];
    return Value::flt(s);
}
Value fRank(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "rank"); return Value::integer(rank(argM(I, a, 0, "rank").get())); }
Value fNorm(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "norm");
    auto m = argM(I, a, 0, "norm");
    Value p = a.pos.size() > 1 ? a.pos[1] : Value::integer(2);
    bool vec = m->r == 1 || m->c == 1;
    if (isKind(p, Kind::Str) && as<StrObj>(p)->s == "fro") vec = true;
    if (vec) {
        double pv = p.isNum() ? p.num() : 2;
        if (std::isinf(pv)) { double mx = 0; for (double x : m->d) mx = std::max(mx, std::fabs(x)); return Value::flt(mx); }
        double s = 0;
        for (double x : m->d) s += std::pow(std::fabs(x), pv);
        return Value::flt(std::pow(s, 1 / pv));
    }
    if (p.isNum() && p.num() == 1) { double mx = 0; for (int64_t j = 0; j < m->c; j++) { double s = 0; for (int64_t i = 0; i < m->r; i++) s += std::fabs(m->d[i * m->c + j]); mx = std::max(mx, s); } return Value::flt(mx); }
    // norma spektralna: pierwiastek z największej wartości własnej A'A
    auto at = toM(I, mTranspose(I, V(m), a), "norm");
    auto ata = matmul(I, at.get(), m.get());
    std::vector<double> vals;
    std::shared_ptr<M> vecs;
    eigSym(I, ata.get(), vals, vecs);
    return Value::flt(std::sqrt(std::max(0.0, vals.empty() ? 0.0 : vals.back())));
}
Value fEig(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "eig");
    std::vector<double> vals;
    std::shared_ptr<M> vecs;
    eigSym(I, argM(I, a, 0, "eig").get(), vals, vecs);
    auto w = newM((int64_t)vals.size(), 1);
    w->d = vals;
    return mkTuple({V(w), V(vecs)});
}
Value fKron(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "kron");
    auto A = argM(I, a, 0, "kron"), B = argM(I, a, 1, "kron");
    auto o = newM(A->r * B->r, A->c * B->c);
    for (int64_t i = 0; i < A->r; i++) for (int64_t j = 0; j < A->c; j++)
        for (int64_t k = 0; k < B->r; k++) for (int64_t l = 0; l < B->c; l++)
            o->d[(i * B->r + k) * o->c + j * B->c + l] = A->d[i * A->c + j] * B->d[k * B->c + l];
    return V(o);
}
Value stack(Interp& I, Args& a, bool horizontal, const char* fn) {
    std::vector<Value> items = a.pos.size() == 1 && !isM(a.pos[0]) ? I.toVector(a.pos[0]) : a.pos;
    std::vector<std::vector<Value>> rows;
    if (horizontal) rows.push_back(items);
    else for (auto& x : items) rows.push_back({x});
    (void)fn;
    return matrixLiteral(I, rows);
}
Value fHstack(Interp& I, Value, Args& a) { return stack(I, a, true, "hstack"); }
Value fVstack(Interp& I, Value, Args& a) { return stack(I, a, false, "vstack"); }
Value fRepmat(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "repmat");
    auto m = argM(I, a, 0, "repmat");
    int64_t rr = argInt(I, a, 1, "repmat"), cc = argInt(I, a, 2, "repmat");
    auto o = newM(m->r * rr, m->c * cc);
    for (int64_t i = 0; i < o->r; i++) for (int64_t j = 0; j < o->c; j++) o->d[i * o->c + j] = m->d[(i % m->r) * m->c + j % m->c];
    return V(o);
}
Value fMeshgrid(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "meshgrid");
    auto x = argM(I, a, 0, "meshgrid"), y = argM(I, a, 1, "meshgrid");
    int64_t nx = (int64_t)x->d.size(), ny = (int64_t)y->d.size();
    auto X = newM(ny, nx), Y = newM(ny, nx);
    for (int64_t i = 0; i < ny; i++) for (int64_t j = 0; j < nx; j++) { X->d[i * nx + j] = x->d[j]; Y->d[i * nx + j] = y->d[i]; }
    return mkTuple({V(X), V(Y)});
}
Value fSize(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "size");
    if (!isM(a.pos[0])) return mkTuple({Value::integer(I.length(a.pos[0]))});
    const M* m = mat(a.pos[0]);
    if (a.pos.size() == 2) return Value::integer(argInt(I, a, 1, "size") == 0 ? m->r : m->c);
    return mkTuple({Value::integer(m->r), Value::integer(m->c)});
}
Value fNumel(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "numel"); return Value::integer(isM(a.pos[0]) ? (int64_t)mat(a.pos[0])->d.size() : I.length(a.pos[0])); }
Value fFind(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "find");
    auto m = argM(I, a, 0, "find");
    std::vector<double> idx;
    for (size_t i = 0; i < m->d.size(); i++) if (m->d[i] != 0) idx.push_back((double)i);
    auto o = newM(1, (int64_t)idx.size());
    o->d = idx;
    return V(o);
}
// wielomiany: współczynniki od najwyższej potęgi (jak w MATLAB)
Value fPolyfit(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "polyfit");
    auto x = argM(I, a, 0, "polyfit"), y = argM(I, a, 1, "polyfit");
    int64_t deg = argInt(I, a, 2, "polyfit"), n = (int64_t)x->d.size();
    if ((int64_t)y->d.size() != n) I.raise("ValueError", "polyfit: x i y muszą mieć tę samą długość");
    if (deg < 0 || deg >= n) I.raise("ValueError", "polyfit: stopień musi być mniejszy niż liczba punktów");
    auto A = newM(n, deg + 1), b = newM(n, 1);
    for (int64_t i = 0; i < n; i++) {
        for (int64_t j = 0; j <= deg; j++) A->d[i * (deg + 1) + j] = std::pow(x->d[i], (double)(deg - j));
        b->d[i] = y->d[i];
    }
    auto c = lstsq(I, A.get(), b.get());
    auto o = newM(1, deg + 1);
    o->d = c->d;
    return V(o);
}
Value fPolyval(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "polyval");
    auto p = argM(I, a, 0, "polyval");
    auto ev = [&](double x) { double s = 0; for (double c : p->d) s = s * x + c; return s; };
    if (a.pos[1].isNum()) return Value::flt(ev(a.pos[1].num()));
    auto x = argM(I, a, 1, "polyval");
    for (auto& v : x->d) v = ev(v);
    return V(x);
}
Value fTrapz(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "trapz");
    if (a.pos.size() == 1) {
        auto y = argM(I, a, 0, "trapz");
        double s = 0;
        for (size_t i = 1; i < y->d.size(); i++) s += (y->d[i] + y->d[i - 1]) / 2;
        return Value::flt(s);
    }
    auto x = argM(I, a, 0, "trapz"), y = argM(I, a, 1, "trapz");
    if (x->d.size() != y->d.size()) I.raise("ValueError", "trapz: x i y muszą mieć tę samą długość");
    double s = 0;
    for (size_t i = 1; i < y->d.size(); i++) s += (x->d[i] - x->d[i - 1]) * (y->d[i] + y->d[i - 1]) / 2;
    return Value::flt(s);
}
Value fInterp1(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "interp1");
    auto x = argM(I, a, 0, "interp1"), y = argM(I, a, 1, "interp1");
    if (x->d.size() != y->d.size() || x->d.size() < 2) I.raise("ValueError", "interp1: x i y muszą mieć tę samą długość (co najmniej 2)");
    for (size_t i = 1; i < x->d.size(); i++) if (x->d[i] <= x->d[i - 1]) I.raise("ValueError", "interp1: x musi być ściśle rosnące");
    auto ev = [&](double q) {
        if (q < x->d.front() || q > x->d.back()) return (double)NAN;   // poza zakresem: NaN (jak MATLAB)
        size_t k = (size_t)(std::upper_bound(x->d.begin(), x->d.end(), q) - x->d.begin());
        if (k == 0) k = 1;
        if (k >= x->d.size()) k = x->d.size() - 1;
        double t = (q - x->d[k - 1]) / (x->d[k] - x->d[k - 1]);
        return y->d[k - 1] + t * (y->d[k] - y->d[k - 1]);
    };
    if (a.pos[2].isNum()) return Value::flt(ev(a.pos[2].num()));
    auto q = argM(I, a, 2, "interp1");
    for (auto& v : q->d) v = ev(v);
    return V(q);
}
Value fTranspose(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "transpose"); return mTranspose(I, V(argM(I, a, 0, "transpose")), a); }
Value fReshape(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "reshape");
    Args b;
    b.pos = {a.pos[1], a.pos[2]};
    return mReshape(I, V(argM(I, a, 0, "reshape")), b);
}

}   // namespace

void installMatrix(Interp& I, const EnvRef& builtins) {
    auto def = [&](const char* n, NativeFn f) { builtins->define(intern(n), mkBuiltin(n, f)); };
    def("zeros", fZeros); def("ones", fOnes); def("full", fFull); def("eye", fEye); def("rand", fRand); def("randn", fRandn);
    def("randi", fRandi); def("rand_seed", fSeed); def("linspace", fLinspace); def("logspace", fLogspace); def("mat", fMat);
    def("diag", fDiag); def("det", fDet); def("inv", fInv); def("solve", fSolve); def("lstsq", fLstsq); def("trace", fTrace);
    def("rank", fRank); def("norm", fNorm); def("eig", fEig); def("kron", fKron); def("hstack", fHstack); def("vstack", fVstack);
    def("repmat", fRepmat); def("meshgrid", fMeshgrid); def("size", fSize); def("numel", fNumel); def("find", fFind);
    def("polyfit", fPolyfit); def("polyval", fPolyval); def("trapz", fTrapz); def("interp1", fInterp1);
    def("transpose", fTranspose); def("reshape", fReshape);
    (void)I;
}

} // namespace ax
