// Axiom — wykresy (moduł `wykres`, alias `pyplot`): plot, scatter, bar, hist, errorbar, fill_between, imshow,
// colorbar, text, contour, subplot, title, xlabel, ylabel, legend, grid, xlim, ylim, axis, xscale / yscale (log),
// semilogx / semilogy / loglog, figure, clf, savefig (SVG / HTML),
// show (otwiera w przeglądarce).
// Rysowanie do SVG bez zależności — ten sam wykres działa w przeglądarce, VS Code i dokumentach.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "interp.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>

namespace ax {

namespace {

struct Series {
    std::string kind;             // line, scatter, bar, fill, image, text
    std::vector<double> x, y;
    std::vector<double> yerr, y2; // errorbar: odchylenia; fill_between: dolna krzywa
    std::vector<double> img;      // imshow: dane (wiersze * kolumny)
    int64_t rows = 0, cols = 0;
    double vmin = 0, vmax = 1;
    std::string cmap, text;
    std::string color, label, dash;
    char marker = 0;              // o s ^ x + .
    double width = 1.8, size = 4;
};
struct Axes {
    std::string title, xlabel, ylabel;
    bool grid = false, legend = false;
    bool hasXlim = false, hasYlim = false;
    double x0 = 0, x1 = 1, y0 = 0, y1 = 1;
    bool equal = false, off = false, invertY = false, colorbar = false;
    bool logx = false, logy = false;   // skala logarytmiczna (xscale / yscale / semilogx / semilogy / loglog)
    std::vector<Series> series;
};
struct Figure {
    int width = 720, height = 480;
    int rows = 1, cols = 1;
    std::vector<Axes> axes{Axes()};
    size_t current = 0;
    std::string suptitle;
};
Figure g_fig;

const char* kPalette[] = {"#1f77b4", "#d62728", "#2ca02c", "#ff7f0e", "#9467bd", "#8c564b", "#e377c2", "#7f7f7f", "#bcbd22", "#17becf"};

Axes& ax() { return g_fig.axes[g_fig.current]; }

std::vector<double> toVec(Interp& I, const Value& v, const char* fn) {
    std::vector<double> out;
    if (matrixIsComplex(v)) I.raise("TypeError", std::string(fn) + "(): dane zespolone — narysuj real(z), imag(z) albo abs(z)");
    if (isKind(v, Kind::Matrix)) return as<MatrixObj>(v)->d;
    if (v.isNum()) return {v.num()};
    I.iterate(v, [&](const Value& x) {
        if (!x.isNum()) I.raise("TypeError", std::string(fn) + "(): dane muszą być liczbami, nie '" + I.typeName(x) + "'");
        out.push_back(x.num());
        return true;
    });
    return out;
}
Value kwv(const Args& a, const char* n) { const Value* v = a.getKw(intern(n)); return v ? *v : Value(); }
std::string kws(Interp& I, const Args& a, const char* n, const std::string& d = "") { Value v = kwv(a, n); return v.isNone() ? d : I.str(v); }

std::string colorName(const std::string& c) {
    static const std::pair<const char*, const char*> names[] = {
        {"r", "#d62728"}, {"g", "#2ca02c"}, {"b", "#1f77b4"}, {"k", "#000000"}, {"m", "#e377c2"}, {"c", "#17becf"}, {"y", "#bcbd22"},
        {"w", "#ffffff"}, {"czerwony", "#d62728"}, {"zielony", "#2ca02c"}, {"niebieski", "#1f77b4"}, {"czarny", "#000000"},
        {"pomaranczowy", "#ff7f0e"}, {"fioletowy", "#9467bd"}};
    for (auto& n : names) if (c == n.first) return n.second;
    return c;
}
// format jak w MATLAB: "r--o" = czerwona przerywana z kółkami
void parseFmt(const std::string& f, Series& s, bool& hasLine) {
    hasLine = f.empty();
    for (size_t i = 0; i < f.size(); i++) {
        char c = f[i];
        if (std::strchr("rgbkmcyw", c)) s.color = colorName(std::string(1, c));
        else if (c == '-' && i + 1 < f.size() && f[i + 1] == '-') { s.dash = "6,4"; hasLine = true; i++; }
        else if (c == '-' && i + 1 < f.size() && f[i + 1] == '.') { s.dash = "6,3,1.5,3"; hasLine = true; i++; }
        else if (c == '-') hasLine = true;
        else if (c == ':') { s.dash = "1.5,3"; hasLine = true; }
        else if (std::strchr("os^x+.*d", c)) s.marker = c == '*' ? 'x' : c;
    }
    if (!hasLine && !s.marker) hasLine = true;
}
std::string nextColor() { return kPalette[ax().series.size() % 10]; }

Value plPlot(Interp& I, Value, Args& a) {
    if (a.pos.empty()) I.raise("TypeError", "plot() wymaga danych");
    size_t i = 0;
    while (i < a.pos.size()) {   // plot(x1, y1, "fmt", x2, y2, ...)
        std::vector<double> x, y;
        std::vector<double> first = toVec(I, a.pos[i], "plot");
        bool haveY = i + 1 < a.pos.size() && !isKind(a.pos[i + 1], Kind::Str);
        if (haveY) { x = first; y = toVec(I, a.pos[i + 1], "plot"); i += 2; }
        else { y = first; for (size_t k = 0; k < y.size(); k++) x.push_back((double)k); i += 1; }
        if (x.size() != y.size()) I.raise("ValueError", "plot(): x i y mają różne długości (" + std::to_string(x.size()) + " i " + std::to_string(y.size()) + ")");
        Series s;
        s.kind = "line";
        s.x = x;
        s.y = y;
        s.color = nextColor();
        bool hasLine = true;
        if (i < a.pos.size() && isKind(a.pos[i], Kind::Str)) { parseFmt(as<StrObj>(a.pos[i])->s, s, hasLine); i++; }
        if (!hasLine) s.kind = "scatter";
        if (!kwv(a, "color").isNone()) s.color = colorName(kws(I, a, "color"));
        s.label = kws(I, a, "label");
        Value lw = kwv(a, "linewidth");
        if (lw.isNum()) s.width = lw.num();
        ax().series.push_back(s);
    }
    return Value();
}
Value plScatter(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "scatter");
    Series s;
    s.kind = "scatter";
    s.x = toVec(I, a.pos[0], "scatter");
    s.y = toVec(I, a.pos[1], "scatter");
    if (s.x.size() != s.y.size()) I.raise("ValueError", "scatter(): x i y mają różne długości");
    s.color = kwv(a, "color").isNone() ? nextColor() : colorName(kws(I, a, "color"));
    s.label = kws(I, a, "label");
    s.marker = 'o';
    Value sz = kwv(a, "s");
    if (sz.isNum()) s.size = std::sqrt(sz.num());
    ax().series.push_back(s);
    return Value();
}
Value plBar(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "bar");
    Series s;
    s.kind = "bar";
    if (a.pos.size() == 1) { s.y = toVec(I, a.pos[0], "bar"); for (size_t k = 0; k < s.y.size(); k++) s.x.push_back((double)k); }
    else { s.x = toVec(I, a.pos[0], "bar"); s.y = toVec(I, a.pos[1], "bar"); }
    if (s.x.size() != s.y.size()) I.raise("ValueError", "bar(): x i wysokości mają różne długości");
    s.color = kwv(a, "color").isNone() ? nextColor() : colorName(kws(I, a, "color"));
    s.label = kws(I, a, "label");
    Value w = kwv(a, "width");
    s.width = w.isNum() ? w.num() : 0.8;
    ax().series.push_back(s);
    return Value();
}
Value plHist(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "hist");
    auto d = toVec(I, a.pos[0], "hist");
    if (d.empty()) I.raise("ValueError", "hist(): brak danych");
    Value bv = kwv(a, "bins");
    int bins = bv.isInt() ? (int)bv.i : 10;
    if (bins < 1) I.raise("ValueError", "hist(): bins musi być >= 1");
    double lo = *std::min_element(d.begin(), d.end()), hi = *std::max_element(d.begin(), d.end());
    if (hi == lo) hi = lo + 1;
    double w = (hi - lo) / bins;
    Series s;
    s.kind = "bar";
    s.y.assign((size_t)bins, 0);
    for (int k = 0; k < bins; k++) s.x.push_back(lo + w * (k + 0.5));
    for (double x : d) s.y[(size_t)std::min(bins - 1, (int)((x - lo) / w))] += 1;
    s.width = w * 0.95;
    s.color = kwv(a, "color").isNone() ? nextColor() : colorName(kws(I, a, "color"));
    s.label = kws(I, a, "label");
    ax().series.push_back(s);
    std::vector<Value> counts;
    for (double c : s.y) counts.push_back(Value::integer((int64_t)c));
    return mkList(counts);
}
Value plErrorbar(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 4, "errorbar");
    Series s;
    s.x = toVec(I, a.pos[0], "errorbar");
    s.y = toVec(I, a.pos[1], "errorbar");
    Value ye = a.pos.size() > 2 && !isKind(a.pos[2], Kind::Str) ? a.pos[2] : kwv(a, "yerr");
    if (ye.isNone()) I.raise("TypeError", "errorbar(x, y, yerr): brak odchyleń yerr");
    s.yerr = toVec(I, ye, "errorbar");
    if (s.yerr.size() == 1) s.yerr.assign(s.y.size(), s.yerr[0]);
    if (s.x.size() != s.y.size() || s.yerr.size() != s.y.size()) I.raise("ValueError", "errorbar(): x, y i yerr muszą mieć tę samą długość");
    s.kind = "line";
    s.color = nextColor();
    bool hasLine = true;
    Value fmt = a.pos.size() > 3 ? a.pos[3] : (a.pos.size() > 2 && isKind(a.pos[2], Kind::Str) ? a.pos[2] : kwv(a, "fmt"));
    if (isKind(fmt, Kind::Str)) parseFmt(as<StrObj>(fmt)->s, s, hasLine);
    else { s.marker = 'o'; hasLine = false; }
    if (!hasLine) s.kind = "scatter";
    if (!kwv(a, "color").isNone()) s.color = colorName(kws(I, a, "color"));
    s.label = kws(I, a, "label");
    Value cs = kwv(a, "capsize");
    s.size = cs.isNum() ? cs.num() : 4;
    ax().series.push_back(s);
    return Value();
}
Value plFillBetween(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "fill_between");
    Series s;
    s.kind = "fill";
    s.x = toVec(I, a.pos[0], "fill_between");
    s.y = toVec(I, a.pos[1], "fill_between");
    s.y2 = a.pos.size() > 2 ? toVec(I, a.pos[2], "fill_between") : std::vector<double>{0.0};
    if (s.y2.size() == 1) s.y2.assign(s.y.size(), s.y2[0]);
    if (s.x.size() != s.y.size() || s.y2.size() != s.y.size()) I.raise("ValueError", "fill_between(): x, y1 i y2 muszą mieć tę samą długość");
    s.color = kwv(a, "color").isNone() ? nextColor() : colorName(kws(I, a, "color"));
    Value al = kwv(a, "alpha");
    s.width = al.isNum() ? al.num() : 0.3;
    s.label = kws(I, a, "label");
    ax().series.push_back(s);
    return Value();
}
Value plImshow(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "imshow");
    Series s;
    s.kind = "image";
    if (isKind(a.pos[0], Kind::Matrix)) {
        auto* m = as<MatrixObj>(a.pos[0]);
        s.rows = m->r; s.cols = m->c; s.img = m->d;
    } else {
        auto rows = I.toVector(a.pos[0]);
        s.rows = (int64_t)rows.size();
        for (auto& r : rows) {
            auto v = toVec(I, r, "imshow");
            if (s.cols == 0) s.cols = (int64_t)v.size();
            if ((int64_t)v.size() != s.cols) I.raise("ValueError", "imshow(): wiersze mają różne długości");
            s.img.insert(s.img.end(), v.begin(), v.end());
        }
    }
    if (s.img.empty()) I.raise("ValueError", "imshow(): brak danych");
    double lo = INFINITY, hi = -INFINITY;
    for (double v : s.img) if (std::isfinite(v)) { lo = std::min(lo, v); hi = std::max(hi, v); }
    if (!std::isfinite(lo)) { lo = 0; hi = 1; }
    Value vmin = kwv(a, "vmin"), vmax = kwv(a, "vmax");
    s.vmin = vmin.isNum() ? vmin.num() : lo;
    s.vmax = vmax.isNum() ? vmax.num() : hi;
    if (s.vmax == s.vmin) s.vmax = s.vmin + 1;
    s.cmap = kws(I, a, "cmap", "viridis");
    for (int64_t c = 0; c < s.cols; c++) s.x.push_back((double)c);
    for (int64_t r = 0; r < s.rows; r++) s.y.push_back((double)r);
    ax().invertY = true;
    ax().series.push_back(s);
    return Value();
}
Value plColorbar(Interp& I, Value, Args&) {
    bool has = false;
    for (auto& s : ax().series) if (s.kind == "image") has = true;
    if (!has) I.raise("ValueError", "colorbar(): najpierw narysuj obraz (imshow)");
    ax().colorbar = true;
    return Value();
}
Value plText(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "text");
    Series s;
    s.kind = "text";
    s.x = {argNum(I, a, 0, "text")};
    s.y = {argNum(I, a, 1, "text")};
    s.text = I.str(a.pos[2]);
    s.color = kwv(a, "color").isNone() ? "#222" : colorName(kws(I, a, "color"));
    Value fs = kwv(a, "fontsize");
    s.size = fs.isNum() ? fs.num() : 12;
    ax().series.push_back(s);
    return Value();
}
// axis("equal") — jednakowa skala osi; axis("off") — bez osi; axis([x0, x1, y0, y1]); axis("auto")
Value plAxis(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "axis");
    if (isKind(a.pos[0], Kind::Str)) {
        std::string m = as<StrObj>(a.pos[0])->s;
        if (m == "equal" || m == "square" || m == "image") ax().equal = true;
        else if (m == "off") ax().off = true;
        else if (m == "on") ax().off = false;
        else if (m == "auto" || m == "normal") { ax().equal = false; ax().hasXlim = ax().hasYlim = false; }
        else if (m == "ij") ax().invertY = true;
        else if (m == "xy") ax().invertY = false;
        else I.raise("ValueError", "axis(): oczekiwano 'equal', 'off', 'on', 'auto', 'ij', 'xy' albo [x0, x1, y0, y1]");
        return Value();
    }
    auto v = toVec(I, a.pos[0], "axis");
    if (v.size() != 4) I.raise("ValueError", "axis([x0, x1, y0, y1]): potrzebne 4 liczby");
    ax().hasXlim = ax().hasYlim = true;
    ax().x0 = v[0]; ax().x1 = v[1]; ax().y0 = v[2]; ax().y1 = v[3];
    return Value();
}

// mapy kolorów: interpolacja między punktami kontrolnymi
std::string cmapColor(const std::string& name, double t) {
    static const double viridis[][3] = {{68, 1, 84}, {59, 82, 139}, {33, 145, 140}, {94, 201, 98}, {253, 231, 37}};
    static const double gray[][3] = {{0, 0, 0}, {255, 255, 255}};
    static const double hot[][3] = {{10, 0, 0}, {230, 0, 0}, {255, 210, 0}, {255, 255, 255}};
    static const double jet[][3] = {{0, 0, 143}, {0, 0, 255}, {0, 255, 255}, {255, 255, 0}, {255, 0, 0}, {128, 0, 0}};
    static const double coolwarm[][3] = {{59, 76, 192}, {221, 221, 221}, {180, 4, 38}};
    const double (*c)[3] = viridis;
    int n = 5;
    if (name == "gray" || name == "grey" || name == "szary") { c = gray; n = 2; }
    else if (name == "hot") { c = hot; n = 4; }
    else if (name == "jet") { c = jet; n = 6; }
    else if (name == "coolwarm") { c = coolwarm; n = 3; }
    if (!std::isfinite(t)) return "#ffffff";
    t = std::min(1.0, std::max(0.0, t)) * (n - 1);
    int i = std::min(n - 2, (int)t);
    double f = t - i;
    char b[16];
    std::snprintf(b, sizeof b, "#%02x%02x%02x", (int)(c[i][0] + (c[i + 1][0] - c[i][0]) * f), (int)(c[i][1] + (c[i + 1][1] - c[i][1]) * f),
                  (int)(c[i][2] + (c[i + 1][2] - c[i][2]) * f));
    return b;
}

// contour(Z) / contour(X, Y, Z) / contour(..., n) / contour(..., levels = [...]): poziomice metodą marching squares.
// Z: wiersze = kolejne y, kolumny = kolejne x (jak w MATLAB-ie); X, Y: wektory albo siatki z meshgrid.
// Każdy poziom to osobna seria linii w kolorze z mapy (cmap, domyślnie viridis); zwraca listę poziomów.
Value plContour(Interp& I, Value, Args& a) {
    if (a.pos.empty() || a.pos.size() > 4) I.raise("TypeError", "contour(Z), contour(X, Y, Z) albo contour(..., n)");
    auto grid = [&](const Value& v, int64_t& r, int64_t& c) {
        if (matrixIsComplex(v)) I.raise("TypeError", "contour(): dane zespolone — narysuj real(Z) albo abs(Z)");
        if (isKind(v, Kind::Matrix)) { auto* m = as<MatrixObj>(v); r = m->r; c = m->c; return m->d; }
        std::vector<double> d;
        auto rows = I.toVector(v);
        r = (int64_t)rows.size();
        c = 0;
        for (auto& row : rows) {
            auto x = toVec(I, row, "contour");
            if (c && (int64_t)x.size() != c) I.raise("ValueError", "contour(): wiersze Z mają różne długości");
            c = (int64_t)x.size();
            d.insert(d.end(), x.begin(), x.end());
        }
        return d;
    };
    size_t zi = a.pos.size() >= 3 ? 2 : 0;
    int64_t R = 0, C = 0;
    std::vector<double> Z = grid(a.pos[zi], R, C);
    if (R < 2 || C < 2) I.raise("ValueError", "contour(): Z musi mieć co najmniej 2 wiersze i 2 kolumny");
    std::vector<double> GX((size_t)(R * C)), GY((size_t)(R * C));
    for (int64_t i = 0; i < R; i++) for (int64_t j = 0; j < C; j++) { GX[(size_t)(i * C + j)] = (double)j; GY[(size_t)(i * C + j)] = (double)i; }
    if (zi == 2) {   // X, Y: wektory (C i R elementów) albo siatki R x C
        auto coords = [&](const Value& v, bool isX, std::vector<double>& G) {
            std::vector<double> d = toVec(I, v, "contour");
            if ((int64_t)d.size() == R * C && !(R == 1 || C == 1)) { G = d; return; }
            if ((int64_t)d.size() != (isX ? C : R))
                I.raise("ValueError", std::string("contour(): ") + (isX ? "X" : "Y") + " musi mieć " + std::to_string(isX ? C : R) +
                                      " elementów albo wymiary Z (" + std::to_string(R) + "x" + std::to_string(C) + ")");
            for (int64_t i = 0; i < R; i++) for (int64_t j = 0; j < C; j++) G[(size_t)(i * C + j)] = d[(size_t)(isX ? j : i)];
        };
        coords(a.pos[0], true, GX);
        coords(a.pos[1], false, GY);
    }
    double lo = INFINITY, hi = -INFINITY;
    for (double v : Z) if (std::isfinite(v)) { lo = std::min(lo, v); hi = std::max(hi, v); }
    if (!std::isfinite(lo)) I.raise("ValueError", "contour(): Z nie ma skończonych wartości");
    std::vector<double> levels;
    Value lv = kwv(a, "levels");
    Value nArg = a.pos.size() == zi + 2 ? a.pos[zi + 1] : Value();
    if (!lv.isNone()) levels = toVec(I, lv, "contour");
    else if (!nArg.isNone() && !nArg.isInt()) levels = toVec(I, nArg, "contour");   // contour(Z, [poziomy])
    else {
        int64_t n = nArg.isInt() ? nArg.i : 10;
        if (n < 1) I.raise("ValueError", "contour(): liczba poziomów musi być dodatnia");
        for (int64_t k = 1; k <= n; k++) levels.push_back(lo + (hi - lo) * (double)k / (double)(n + 1));
    }
    std::string cmap = kws(I, a, "cmap", "viridis");
    std::string fixed = kwv(a, "colors").isNone() ? "" : colorName(kws(I, a, "colors"));
    double lmin = levels.empty() ? 0 : *std::min_element(levels.begin(), levels.end());
    double lmax = levels.empty() ? 1 : *std::max_element(levels.begin(), levels.end());
    std::vector<Value> out;
    for (double L : levels) {
        Series s;
        s.kind = "line";
        s.width = 1.4;
        s.color = !fixed.empty() ? fixed : cmapColor(cmap, lmax > lmin ? (L - lmin) / (lmax - lmin) : 0.5);
        auto at = [&](int64_t i, int64_t j) { return Z[(size_t)(i * C + j)]; };
        // punkt na krawędzi między węzłami (i1, j1) i (i2, j2)
        auto cross = [&](int64_t i1, int64_t j1, int64_t i2, int64_t j2, double& x, double& y) {
            double za = at(i1, j1), zb = at(i2, j2);
            double t = zb == za ? 0.5 : (L - za) / (zb - za);
            size_t p = (size_t)(i1 * C + j1), q = (size_t)(i2 * C + j2);
            x = GX[p] + t * (GX[q] - GX[p]);
            y = GY[p] + t * (GY[q] - GY[p]);
        };
        auto seg = [&](double x1, double y1, double x2, double y2) {
            s.x.insert(s.x.end(), {x1, x2, NAN});
            s.y.insert(s.y.end(), {y1, y2, NAN});
        };
        for (int64_t i = 0; i + 1 < R; i++)
            for (int64_t j = 0; j + 1 < C; j++) {
                double z00 = at(i, j), z01 = at(i, j + 1), z11 = at(i + 1, j + 1), z10 = at(i + 1, j);
                if (!std::isfinite(z00) || !std::isfinite(z01) || !std::isfinite(z11) || !std::isfinite(z10)) continue;
                bool b00 = z00 > L, b01 = z01 > L, b11 = z11 > L, b10 = z10 > L;
                // krawędzie wokół komórki: e0 (00-01), e1 (01-11), e2 (11-10), e3 (10-00)
                bool e[4] = {b00 != b01, b01 != b11, b11 != b10, b10 != b00};
                double px[4], py[4];
                if (e[0]) cross(i, j, i, j + 1, px[0], py[0]);
                if (e[1]) cross(i, j + 1, i + 1, j + 1, px[1], py[1]);
                if (e[2]) cross(i + 1, j + 1, i + 1, j, px[2], py[2]);
                if (e[3]) cross(i + 1, j, i, j, px[3], py[3]);
                int n = e[0] + e[1] + e[2] + e[3];
                if (n == 2) {
                    int k1 = -1, k2 = -1;
                    for (int k = 0; k < 4; k++) if (e[k]) { if (k1 < 0) k1 = k; else k2 = k; }
                    seg(px[k1], py[k1], px[k2], py[k2]);
                } else if (n == 4) {   // punkt siodłowy: rozstrzyga wartość w środku komórki
                    bool center = (z00 + z01 + z11 + z10) / 4 > L;
                    if (center == b00) { seg(px[0], py[0], px[1], py[1]); seg(px[2], py[2], px[3], py[3]); }
                    else { seg(px[3], py[3], px[0], py[0]); seg(px[1], py[1], px[2], py[2]); }
                }
            }
        if (!s.x.empty()) ax().series.push_back(s);
        out.push_back(Value::flt(L));
    }
    return mkList(out);
}

// skala osi: xscale("log") / yscale("linear"); semilogx / semilogy / loglog = plot + skala
Value plScale(Interp& I, Args& a, const char* fn, bool& flag) {
    argCount(I, a, 1, 1, fn);
    std::string m = argStr(I, a, 0, fn);
    if (m == "log") flag = true;
    else if (m == "linear") flag = false;
    else I.raise("ValueError", std::string(fn) + "(): oczekiwano 'log' albo 'linear'");
    return Value();
}
Value plXscale(Interp& I, Value, Args& a) { return plScale(I, a, "xscale", ax().logx); }
Value plYscale(Interp& I, Value, Args& a) { return plScale(I, a, "yscale", ax().logy); }
Value plSemilogx(Interp& I, Value, Args& a) { ax().logx = true; return plPlot(I, Value(), a); }
Value plSemilogy(Interp& I, Value, Args& a) { ax().logy = true; return plPlot(I, Value(), a); }
Value plLoglog(Interp& I, Value, Args& a) { ax().logx = ax().logy = true; return plPlot(I, Value(), a); }

Value plTitle(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "title"); ax().title = I.str(a.pos[0]); return Value(); }
Value plXlabel(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "xlabel"); ax().xlabel = I.str(a.pos[0]); return Value(); }
Value plYlabel(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "ylabel"); ax().ylabel = I.str(a.pos[0]); return Value(); }
Value plSuptitle(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "suptitle"); g_fig.suptitle = I.str(a.pos[0]); return Value(); }
Value plLegend(Interp& I, Value, Args& a) {
    ax().legend = true;
    if (!a.pos.empty()) {   // legend(["a", "b"])
        auto labels = I.toVector(a.pos[0]);
        for (size_t k = 0; k < labels.size() && k < ax().series.size(); k++) ax().series[k].label = I.str(labels[k]);
    }
    return Value();
}
Value plGrid(Interp& I, Value, Args& a) { ax().grid = a.pos.empty() || I.truthy(a.pos[0]); return Value(); }
Value plXlim(Interp& I, Value, Args& a) { argCount(I, a, 2, 2, "xlim"); ax().hasXlim = true; ax().x0 = argNum(I, a, 0, "xlim"); ax().x1 = argNum(I, a, 1, "xlim"); return Value(); }
Value plYlim(Interp& I, Value, Args& a) { argCount(I, a, 2, 2, "ylim"); ax().hasYlim = true; ax().y0 = argNum(I, a, 0, "ylim"); ax().y1 = argNum(I, a, 1, "ylim"); return Value(); }
Value plFigure(Interp& I, Value, Args& a) {
    g_fig = Figure();
    Value w = kwv(a, "width"), h = kwv(a, "height");
    if (w.isInt()) g_fig.width = (int)w.i;
    if (h.isInt()) g_fig.height = (int)h.i;
    (void)I;
    return Value();
}
Value plSubplot(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "subplot");
    int r = (int)argInt(I, a, 0, "subplot"), c = (int)argInt(I, a, 1, "subplot"), idx = (int)argInt(I, a, 2, "subplot");
    if (r < 1 || c < 1 || idx < 1 || idx > r * c) I.raise("ValueError", "subplot(wiersze, kolumny, numer): numer od 1 do wiersze*kolumny (jak w MATLAB)");
    if (r != g_fig.rows || c != g_fig.cols) {
        g_fig.rows = r;
        g_fig.cols = c;
        g_fig.axes.assign((size_t)(r * c), Axes());
        if (g_fig.width == 720 && c > 1) g_fig.width = 380 * c;
        if (g_fig.height == 480 && r > 1) g_fig.height = 320 * r;
    }
    g_fig.current = (size_t)(idx - 1);
    return Value();
}

// ---------------------------------------------------------------- SVG
std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '&') o += "&amp;"; else if (c == '"') o += "&quot;"; else o += c;
    }
    return o;
}
std::string f2(double v) { char b[32]; std::snprintf(b, sizeof b, "%.2f", v); return b; }
std::string tickLabel(double v, double step) {
    if (std::fabs(v) < step * 1e-9) v = 0;
    char b[32];
    int dec = std::max(0, (int)-std::floor(std::log10(step) + 1e-9));
    if (std::fabs(v) >= 1e6 || (std::fabs(v) < 1e-4 && v != 0)) std::snprintf(b, sizeof b, "%.2g", v);
    else std::snprintf(b, sizeof b, "%.*f", std::min(dec, 8), v);
    return b;
}
std::vector<double> niceTicks(double lo, double hi, double& step) {
    double span = hi - lo;
    if (span <= 0) span = 1;
    double raw = span / 6, mag = std::pow(10, std::floor(std::log10(raw)));
    double n = raw / mag;
    step = (n < 1.5 ? 1 : n < 3 ? 2 : n < 7 ? 5 : 10) * mag;
    std::vector<double> t;
    for (double v = std::ceil(lo / step - 1e-9) * step; v <= hi + step * 1e-9; v += step) t.push_back(v);
    return t;
}

void renderAxes(std::ostringstream& o, const Axes& A, double X, double Y, double W, double H) {
    double ml = A.off ? 16 : 62, mr = A.colorbar ? 86 : 16, mt = A.title.empty() ? 16 : 34, mb = A.xlabel.empty() ? (A.off ? 16 : 34) : 52;
    double px = X + ml, py = Y + mt, pw = W - ml - mr, ph = H - mt - mb;
    const Series* image = nullptr;
    // zakres danych
    // Skala log: zakres i podziałka liczone w log10; wartości <= 0 pomijane przy zakresie, a przy rysowaniu wypadają poza obszar.
    auto okx = [&](double v) { return std::isfinite(v) && (!A.logx || v > 0); };
    auto oky = [&](double v) { return std::isfinite(v) && (!A.logy || v > 0); };
    double x0 = INFINITY, x1 = -INFINITY, y0 = INFINITY, y1 = -INFINITY;
    auto extY = [&](double v) { if (oky(v)) { y0 = std::min(y0, v); y1 = std::max(y1, v); } };
    for (auto& s : A.series) {
        if (s.kind == "image") {
            image = &s;
            x0 = std::min(x0, -0.5); x1 = std::max(x1, (double)s.cols - 0.5);
            y0 = std::min(y0, -0.5); y1 = std::max(y1, (double)s.rows - 0.5);
            continue;
        }
        for (size_t k = 0; k < s.x.size(); k++) {
            if (!okx(s.x[k]) || !oky(s.y[k])) continue;
            if (!s.yerr.empty()) { extY(s.y[k] - std::fabs(s.yerr[k])); extY(s.y[k] + std::fabs(s.yerr[k])); }
            if (!s.y2.empty()) extY(s.y2[k]);
            double hw = s.kind == "bar" ? s.width / 2 : 0;
            if (okx(s.x[k] - hw)) x0 = std::min(x0, s.x[k] - hw);
            x1 = std::max(x1, s.x[k] + hw);
            extY(s.y[k]);
            if (s.kind == "bar" && !A.logy) { y0 = std::min(y0, 0.0); y1 = std::max(y1, 0.0); }
        }
    }
    if (!std::isfinite(x0)) { x0 = A.logx ? 1 : 0; x1 = A.logx ? 10 : 1; }
    if (!std::isfinite(y0)) { y0 = A.logy ? 1 : 0; y1 = A.logy ? 10 : 1; }
    if (A.logx) { x0 = std::log10(x0); x1 = std::log10(x1); }
    if (A.logy) { y0 = std::log10(y0); y1 = std::log10(y1); }
    if (x1 == x0) { x0 -= 0.5; x1 += 0.5; }
    if (y1 == y0) { y0 -= 0.5; y1 += 0.5; }
    if (!A.hasYlim && !image) { double pad = (y1 - y0) * 0.05; y0 -= pad; y1 += pad; }
    bool markers = false;
    for (auto& s : A.series) if (s.marker || s.kind == "scatter" || !s.yerr.empty()) markers = true;
    if (!A.hasXlim && !image && markers) { double pad = (x1 - x0) * 0.04; x0 -= pad; x1 += pad; }
    auto lim = [](double v, bool lg) { return lg ? std::log10(v > 0 ? v : 1e-300) : v; };
    if (A.hasXlim) { x0 = lim(A.x0, A.logx); x1 = lim(A.x1, A.logx); }
    if (A.hasYlim) { y0 = lim(A.y0, A.logy); y1 = lim(A.y1, A.logy); }
    if (A.equal) {   // jednakowa skala: rozszerzamy zakres osi, której jednostka jest "większa"
        double ux = (x1 - x0) / pw, uy = (y1 - y0) / ph;
        if (ux > uy) { double c = (y0 + y1) / 2, h = ux * ph / 2; y0 = c - h; y1 = c + h; }
        else { double c = (x0 + x1) / 2, h = uy * pw / 2; x0 = c - h; x1 = c + h; }
    }
    // wartość <= 0 na osi log: daleko poza obszarem (przycina ją clipPath), np. podstawa słupka
    auto tx = [&](double v) { return !A.logx ? v : v > 0 ? std::log10(v) : x0 - 10 * (x1 - x0); };
    auto ty = [&](double v) { return !A.logy ? v : v > 0 ? std::log10(v) : y0 - 10 * (y1 - y0); };
    auto sx = [&](double v) { return px + (tx(v) - x0) / (x1 - x0) * pw; };
    auto sy = [&](double v) { return A.invertY ? py + (ty(v) - y0) / (y1 - y0) * ph : py + ph - (ty(v) - y0) / (y1 - y0) * ph; };
    if (!A.off)
        o << "<rect x=\"" << f2(px) << "\" y=\"" << f2(py) << "\" width=\"" << f2(pw) << "\" height=\"" << f2(ph)
          << "\" fill=\"#ffffff\" stroke=\"#444\" stroke-width=\"1\"/>\n";
    // podziałka: (wartość, etykieta; pusta = kreska pomocnicza bez opisu)
    auto ticks = [&](double lo, double hi, bool lg) {
        std::vector<std::pair<double, std::string>> t;
        double st;
        if (!lg) { for (double v : niceTicks(lo, hi, st)) t.push_back({v, tickLabel(v, st)}); return t; }
        int e0 = (int)std::ceil(lo - 1e-9), e1 = (int)std::floor(hi + 1e-9);
        if (e1 - e0 < 1) {   // mniej niż dekada: zwykła podziałka na wartościach
            for (double v : niceTicks(std::pow(10, lo), std::pow(10, hi), st)) if (v > 0) t.push_back({v, tickLabel(v, st)});
            return t;
        }
        int every = std::max(1, (e1 - e0 + 7) / 8);   // przy wielu dekadach co druga / trzecia etykieta
        for (int e = (int)std::floor(lo); e <= e1; e++) {
            double v = std::pow(10, e);
            if (e >= e0 && (e - e0) % every == 0) {
                char b[32];
                if (e >= 0 && e <= 5) std::snprintf(b, sizeof b, "%.0f", v);
                else if (e < 0 && e >= -3) std::snprintf(b, sizeof b, "%.*f", -e, v);
                else std::snprintf(b, sizeof b, "1e%d", e);
                t.push_back({v, b});
            } else if (e >= e0) t.push_back({v, ""});
            if (every == 1)
                for (int k = 2; k <= 9; k++) {
                    double m = k * v;
                    if (std::log10(m) >= lo - 1e-9 && std::log10(m) <= hi + 1e-9) t.push_back({m, ""});
                }
        }
        return t;
    };
    auto xt = ticks(x0, x1, A.logx), yt = ticks(y0, y1, A.logy);
    if (A.off) { xt.clear(); yt.clear(); }
    for (auto& [v, label] : xt) {
        double xx = sx(v);
        bool minor = label.empty();
        if (A.grid) o << "<line x1=\"" << f2(xx) << "\" y1=\"" << f2(py) << "\" x2=\"" << f2(xx) << "\" y2=\"" << f2(py + ph) << "\" stroke=\"" << (minor ? "#eee" : "#ddd") << "\"/>\n";
        o << "<line x1=\"" << f2(xx) << "\" y1=\"" << f2(py + ph) << "\" x2=\"" << f2(xx) << "\" y2=\"" << f2(py + ph + (minor ? 3 : 5)) << "\" stroke=\"#444\"/>\n";
        if (!minor) o << "<text x=\"" << f2(xx) << "\" y=\"" << f2(py + ph + 18) << "\" text-anchor=\"middle\">" << label << "</text>\n";
    }
    for (auto& [v, label] : yt) {
        double yy = sy(v);
        bool minor = label.empty();
        if (A.grid) o << "<line x1=\"" << f2(px) << "\" y1=\"" << f2(yy) << "\" x2=\"" << f2(px + pw) << "\" y2=\"" << f2(yy) << "\" stroke=\"" << (minor ? "#eee" : "#ddd") << "\"/>\n";
        o << "<line x1=\"" << f2(px - (minor ? 3 : 5)) << "\" y1=\"" << f2(yy) << "\" x2=\"" << f2(px) << "\" y2=\"" << f2(yy) << "\" stroke=\"#444\"/>\n";
        if (!minor) o << "<text x=\"" << f2(px - 8) << "\" y=\"" << f2(yy + 4) << "\" text-anchor=\"end\">" << label << "</text>\n";
    }
    std::string clip = "c" + std::to_string((int)X) + "_" + std::to_string((int)Y);
    o << "<clipPath id=\"" << clip << "\"><rect x=\"" << f2(px) << "\" y=\"" << f2(py) << "\" width=\"" << f2(pw) << "\" height=\"" << f2(ph) << "\"/></clipPath>\n";
    o << "<g clip-path=\"url(#" << clip << ")\">\n";
    for (auto& s : A.series) {
        if (s.kind == "image") {
            for (int64_t r = 0; r < s.rows; r++)
                for (int64_t c = 0; c < s.cols; c++) {
                    double l = sx((double)c - 0.5), rr = sx((double)c + 0.5), t = sy((double)r - 0.5), b = sy((double)r + 0.5);
                    if (t > b) std::swap(t, b);
                    double v = s.img[(size_t)(r * s.cols + c)];
                    o << "<rect x=\"" << f2(l) << "\" y=\"" << f2(t) << "\" width=\"" << f2(rr - l + 0.3) << "\" height=\"" << f2(b - t + 0.3)
                      << "\" fill=\"" << cmapColor(s.cmap, (v - s.vmin) / (s.vmax - s.vmin)) << "\" shape-rendering=\"crispEdges\"/>\n";
                }
            continue;
        }
        if (s.kind == "fill") {
            std::string pts;
            for (size_t k = 0; k < s.x.size(); k++) pts += f2(sx(s.x[k])) + "," + f2(sy(s.y[k])) + " ";
            for (size_t k = s.x.size(); k-- > 0;) pts += f2(sx(s.x[k])) + "," + f2(sy(s.y2[k])) + " ";
            o << "<polygon points=\"" << pts << "\" fill=\"" << s.color << "\" fill-opacity=\"" << f2(s.width) << "\" stroke=\"none\"/>\n";
            continue;
        }
        if (s.kind == "text") {
            o << "<text x=\"" << f2(sx(s.x[0])) << "\" y=\"" << f2(sy(s.y[0])) << "\" fill=\"" << s.color << "\" font-size=\"" << f2(s.size) << "\">"
              << esc(s.text) << "</text>\n";
            continue;
        }
        if (!s.yerr.empty()) {   // errorbar: odcinki pionowe z poprzeczkami
            for (size_t k = 0; k < s.x.size(); k++) {
                if (!std::isfinite(s.x[k]) || !std::isfinite(s.y[k])) continue;
                double cx = sx(s.x[k]), ya = sy(s.y[k] - s.yerr[k]), yb = sy(s.y[k] + s.yerr[k]), cap = s.size;
                o << "<path d=\"M" << f2(cx) << "," << f2(ya) << "L" << f2(cx) << "," << f2(yb) << "M" << f2(cx - cap) << "," << f2(ya) << "L" << f2(cx + cap)
                  << "," << f2(ya) << "M" << f2(cx - cap) << "," << f2(yb) << "L" << f2(cx + cap) << "," << f2(yb) << "\" stroke=\"" << s.color
                  << "\" stroke-width=\"1.3\" fill=\"none\"/>\n";
            }
        }
        if (s.kind == "bar") {
            for (size_t k = 0; k < s.x.size(); k++) {
                double l = sx(s.x[k] - s.width / 2), r = sx(s.x[k] + s.width / 2), top = sy(std::max(0.0, s.y[k])), bot = sy(std::min(0.0, s.y[k]));
                o << "<rect x=\"" << f2(l) << "\" y=\"" << f2(top) << "\" width=\"" << f2(std::max(0.5, r - l)) << "\" height=\"" << f2(bot - top)
                  << "\" fill=\"" << s.color << "\" fill-opacity=\"0.85\"/>\n";
            }
            continue;
        }
        if (s.kind == "line") {
            std::string pts;
            auto flush = [&]() {
                if (pts.empty()) return;
                o << "<polyline fill=\"none\" stroke=\"" << s.color << "\" stroke-width=\"" << f2(s.width) << "\"";
                if (!s.dash.empty()) o << " stroke-dasharray=\"" << s.dash << "\"";
                o << " stroke-linejoin=\"round\" points=\"" << pts << "\"/>\n";
                pts.clear();
            };
            for (size_t k = 0; k < s.x.size(); k++) {
                if (!std::isfinite(s.x[k]) || !std::isfinite(s.y[k])) { flush(); continue; }   // NaN przerywa linię
                pts += f2(sx(s.x[k])) + "," + f2(sy(s.y[k])) + " ";
            }
            flush();
        }
        if (s.marker || s.kind == "scatter") {
            char mk = s.marker ? s.marker : 'o';
            double r = s.yerr.empty() ? s.size : 4;
            for (size_t k = 0; k < s.x.size(); k++) {
                if (!std::isfinite(s.x[k]) || !std::isfinite(s.y[k])) continue;
                double cx = sx(s.x[k]), cy = sy(s.y[k]);
                if (mk == 's') o << "<rect x=\"" << f2(cx - r) << "\" y=\"" << f2(cy - r) << "\" width=\"" << f2(2 * r) << "\" height=\"" << f2(2 * r) << "\" fill=\"" << s.color << "\"/>\n";
                else if (mk == '^') o << "<polygon points=\"" << f2(cx) << "," << f2(cy - r) << " " << f2(cx - r) << "," << f2(cy + r) << " " << f2(cx + r) << "," << f2(cy + r) << "\" fill=\"" << s.color << "\"/>\n";
                else if (mk == 'x' || mk == '+') {
                    double d = mk == 'x' ? r : 0, e = mk == 'x' ? r : r;
                    o << "<path d=\"M" << f2(cx - e) << "," << f2(cy - d) << "L" << f2(cx + e) << "," << f2(cy + d) << "M" << f2(cx - (mk == 'x' ? e : 0)) << ","
                      << f2(cy + (mk == 'x' ? d : -r)) << "L" << f2(cx + (mk == 'x' ? e : 0)) << "," << f2(cy - (mk == 'x' ? d : -r)) << "\" stroke=\"" << s.color << "\" stroke-width=\"1.5\"/>\n";
                } else o << "<circle cx=\"" << f2(cx) << "\" cy=\"" << f2(cy) << "\" r=\"" << f2(mk == '.' ? 1.5 : r) << "\" fill=\"" << s.color << "\"/>\n";
            }
        }
    }
    o << "</g>\n";
    if (A.colorbar && image) {   // pasek kolorów z podziałką
        double bx = px + pw + 14, bw = 16, n = 64;
        for (int k = 0; k < (int)n; k++) {
            double t = (k + 0.5) / n, yy = py + ph - (k + 1) * ph / n;
            o << "<rect x=\"" << f2(bx) << "\" y=\"" << f2(yy) << "\" width=\"" << f2(bw) << "\" height=\"" << f2(ph / n + 0.4) << "\" fill=\""
              << cmapColor(image->cmap, t) << "\"/>\n";
        }
        o << "<rect x=\"" << f2(bx) << "\" y=\"" << f2(py) << "\" width=\"" << f2(bw) << "\" height=\"" << f2(ph) << "\" fill=\"none\" stroke=\"#444\"/>\n";
        double cs;
        for (double v : niceTicks(image->vmin, image->vmax, cs)) {
            double yy = py + ph - (v - image->vmin) / (image->vmax - image->vmin) * ph;
            o << "<line x1=\"" << f2(bx + bw) << "\" y1=\"" << f2(yy) << "\" x2=\"" << f2(bx + bw + 4) << "\" y2=\"" << f2(yy) << "\" stroke=\"#444\"/>\n";
            o << "<text x=\"" << f2(bx + bw + 7) << "\" y=\"" << f2(yy + 4) << "\">" << tickLabel(v, cs) << "</text>\n";
        }
    }
    if (!A.title.empty()) o << "<text x=\"" << f2(px + pw / 2) << "\" y=\"" << f2(Y + 22) << "\" text-anchor=\"middle\" font-size=\"15\" font-weight=\"bold\">" << esc(A.title) << "</text>\n";
    if (!A.xlabel.empty()) o << "<text x=\"" << f2(px + pw / 2) << "\" y=\"" << f2(py + ph + 40) << "\" text-anchor=\"middle\">" << esc(A.xlabel) << "</text>\n";
    if (!A.ylabel.empty())
        o << "<text transform=\"translate(" << f2(X + 16) << "," << f2(py + ph / 2) << ") rotate(-90)\" text-anchor=\"middle\">" << esc(A.ylabel) << "</text>\n";
    if (A.legend) {
        std::vector<const Series*> lab;
        for (auto& s : A.series) if (!s.label.empty()) lab.push_back(&s);
        if (!lab.empty()) {
            size_t maxLen = 0;
            for (auto* s : lab) maxLen = std::max(maxLen, utf8Length(s->label));
            double lw = 40 + 7.2 * (double)maxLen, lh = 8 + 18 * (double)lab.size(), lx = px + pw - lw - 8, ly = py + 8;
            o << "<rect x=\"" << f2(lx) << "\" y=\"" << f2(ly) << "\" width=\"" << f2(lw) << "\" height=\"" << f2(lh) << "\" fill=\"#fff\" fill-opacity=\"0.9\" stroke=\"#bbb\"/>\n";
            for (size_t k = 0; k < lab.size(); k++) {
                double yy = ly + 16 + 18 * (double)k;
                if (lab[k]->kind == "bar" || lab[k]->kind == "fill") o << "<rect x=\"" << f2(lx + 8) << "\" y=\"" << f2(yy - 9) << "\" width=\"18\" height=\"10\" fill=\"" << lab[k]->color << "\"/>\n";
                else o << "<line x1=\"" << f2(lx + 8) << "\" y1=\"" << f2(yy - 4) << "\" x2=\"" << f2(lx + 26) << "\" y2=\"" << f2(yy - 4) << "\" stroke=\"" << lab[k]->color << "\" stroke-width=\"2.5\"/>\n";
                o << "<text x=\"" << f2(lx + 32) << "\" y=\"" << f2(yy) << "\">" << esc(lab[k]->label) << "</text>\n";
            }
        }
    }
}

std::string renderSvg() {
    std::ostringstream o;
    double top = g_fig.suptitle.empty() ? 0 : 30;
    o << "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" << g_fig.width << "\" height=\"" << g_fig.height + (int)top
      << "\" font-family=\"Segoe UI, Helvetica, Arial, sans-serif\" font-size=\"12\" fill=\"#222\">\n";
    o << "<rect width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>\n";
    if (top > 0) o << "<text x=\"" << g_fig.width / 2 << "\" y=\"22\" text-anchor=\"middle\" font-size=\"16\" font-weight=\"bold\">" << esc(g_fig.suptitle) << "</text>\n";
    double cw = (double)g_fig.width / g_fig.cols, ch = (double)g_fig.height / g_fig.rows;
    for (size_t k = 0; k < g_fig.axes.size(); k++) {
        int r = (int)k / g_fig.cols, c = (int)k % g_fig.cols;
        renderAxes(o, g_fig.axes[k], c * cw, top + r * ch, cw, ch);
    }
    o << "</svg>\n";
    return o.str();
}

Value plSavefig(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "savefig");
    std::string path = argStr(I, a, 0, "savefig");
    std::string svg = renderSvg();
    std::string ext = path.size() > 5 ? path.substr(path.size() - 5) : "";
    std::string data = strLower(ext) == ".html" ? "<!doctype html><meta charset=\"utf-8\"><title>Axiom</title><body style=\"margin:0\">" + svg + "</body>" : svg;
    std::FILE* f = openFileUtf8(path, "wb");
    if (!f) I.raise("OSError", "savefig: nie można zapisać pliku '" + path + "'");
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    return mkStr(path);
}
Value plSvg(Interp&, Value, Args&) { return mkStr(renderSvg()); }
Value plShow(Interp& I, Value, Args& a) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path p = fs::temp_directory_path(ec) / fs::u8path("axiom_wykres_" + std::to_string(stamp) + ".html");
    auto u = p.u8string();
    std::string path(u.begin(), u.end());
    Args b;
    b.pos.push_back(mkStr(path));
    plSavefig(I, Value(), b);
    std::fflush(stdout);
#ifdef _WIN32
    std::string cmd = "start \"\" \"" + path + "\"";
#elif defined(__APPLE__)
    std::string cmd = "open \"" + path + "\"";
#else
    std::string cmd = "xdg-open \"" + path + "\" >/dev/null 2>&1 &";
#endif
    if (!I.truthy(a.getKw(intern("open")) ? *a.getKw(intern("open")) : Value::boolean(true))) return mkStr(path);
    int rc = std::system(cmd.c_str());
    (void)rc;
    return mkStr(path);
}
Value plClf(Interp&, Value, Args&) { Figure f; f.width = g_fig.width; f.height = g_fig.height; g_fig = f; return Value(); }
Value plHold(Interp&, Value, Args&) { return Value(); }   // serie zawsze się dokładają (do figure() / clf())

} // namespace

Value plotModule(Interp& I) {
    (void)I;
    auto m = std::make_shared<ModuleObj>("wykres");
    std::pair<const char*, NativeFn> fns[] = {
        {"plot", plPlot}, {"scatter", plScatter}, {"bar", plBar}, {"hist", plHist}, {"title", plTitle}, {"xlabel", plXlabel},
        {"ylabel", plYlabel}, {"suptitle", plSuptitle}, {"legend", plLegend}, {"grid", plGrid}, {"xlim", plXlim}, {"ylim", plYlim},
        {"figure", plFigure}, {"subplot", plSubplot}, {"savefig", plSavefig}, {"show", plShow}, {"clf", plClf}, {"hold", plHold},
        {"svg", plSvg}, {"errorbar", plErrorbar}, {"fill_between", plFillBetween}, {"imshow", plImshow}, {"colorbar", plColorbar},
        {"text", plText}, {"axis", plAxis}, {"contour", plContour}, {"xscale", plXscale}, {"yscale", plYscale},
        {"semilogx", plSemilogx}, {"semilogy", plSemilogy}, {"loglog", plLoglog},
    };
    for (auto& f : fns) m->natives[intern(f.first)] = mkBuiltin(f.first, f.second);
    return Value::obj(m);
}

} // namespace ax
