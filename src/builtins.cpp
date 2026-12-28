// Axiom — funkcje, typy, metody i moduły wbudowane.
#include "fast.h"
#include <cmath>
#include <algorithm>
#include <numeric>
#include <chrono>
#include <thread>
#include <random>
#include <cstring>
#include <climits>

namespace ax {

static int N(const char* s) { return intern(s); }

// ======================================================================= argumenty
[[noreturn]] AX_NOINLINE static void badArgCount(Interp& I, const Args& a, size_t lo, size_t hi, const char* fn) {
        std::string m = std::string(fn) + "() przyjmuje ";
        if (lo == hi) m += std::to_string(lo);
        else if (hi == SIZE_MAX) m += "co najmniej " + std::to_string(lo);
        else m += "od " + std::to_string(lo) + " do " + std::to_string(hi);
        I.raise("TypeError", m + " argumentów, podano " + std::to_string(a.pos.size()));
}
void argCount(Interp& I, const Args& a, size_t lo, size_t hi, const char* fn) {
    if (a.pos.size() < lo || a.pos.size() > hi) badArgCount(I, a, lo, hi, fn);
}
int64_t argInt(Interp& I, const Args& a, size_t i, const char* fn) {
    const Value& v = a.pos.at(i);
    if (v.isInt()) return v.i;
    if (v.isBool()) return v.b;
    I.raise("TypeError", std::string(fn) + "(): argument " + std::to_string(i + 1) + " musi być liczbą całkowitą, nie '" + I.typeName(v) + "'");
}
double argNum(Interp& I, const Args& a, size_t i, const char* fn) {
    const Value& v = a.pos.at(i);
    if (v.isNum()) return v.num();
    if (isKind(v, Kind::BigInt)) return bigToDouble(v);
    I.raise("TypeError", std::string(fn) + "(): argument " + std::to_string(i + 1) + " musi być liczbą, nie '" + I.typeName(v) + "'");
}
const std::string& argStr(Interp& I, const Args& a, size_t i, const char* fn) {
    const Value& v = a.pos.at(i);
    if (isKind(v, Kind::Str)) return as<StrObj>(v)->s;
    I.raise("TypeError", std::string(fn) + "(): argument " + std::to_string(i + 1) + " musi być tekstem, nie '" + I.typeName(v) + "'");
}
static Value kwOr(const Args& a, const char* name, Value d = Value()) {
    if (const Value* v = a.getKw(N(name))) return *v;
    return d;
}

static Value classValue(Interp& I, ClassObj* c) {
    for (auto& r : I.classRefs) if (r.get() == c) return Value::obj(r);
    return Value();
}

static std::mt19937_64& rng() { static std::mt19937_64 g(std::random_device{}()); return g; }

// ======================================================================= konstruktory typów
static Value ctorInt(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 2, "int");
    if (a.pos.empty()) return Value::integer(0);
    const Value& v = a.pos[0];
    Value baseV = a.pos.size() > 1 ? a.pos[1] : kwOr(a, "base", Value::integer(10));
    if (v.isInt() || isKind(v, Kind::BigInt)) return v;
    if (v.isBool()) return Value::integer(v.b);
    if (v.isFloat()) {
        if (std::isnan(v.f) || std::isinf(v.f)) I.raise("ValueError", "nie można zamienić " + fmtFloat(v.f) + " na int");
        if (std::fabs(v.f) >= 9.2233720368547758e18) {
            char buf[400];
            std::snprintf(buf, sizeof buf, "%.0f", std::trunc(v.f));
            return parseBigInt(buf, 10);
        }
        return Value::integer((int64_t)std::trunc(v.f));
    }
    if (isKind(v, Kind::Str)) {
        std::string s = as<StrObj>(v)->s;
        s.erase(std::remove(s.begin(), s.end(), '_'), s.end());
        size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
        if (b == std::string::npos) I.raise("ValueError", "niepoprawny literał int: ''");
        s = s.substr(b, e - b + 1);
        int base = (int)baseV.i;
        const char* p = s.c_str();
        bool neg = false;
        if (*p == '+' || *p == '-') { neg = *p == '-'; p++; }
        if ((base == 16 || base == 0) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base = 16; p += 2; }
        else if ((base == 8 || base == 0) && p[0] == '0' && (p[1] == 'o' || p[1] == 'O')) { base = 8; p += 2; }
        else if ((base == 2 || base == 0) && p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) { base = 2; p += 2; }
        if (base == 0) base = 10;
        char* end;
        errno = 0;
        unsigned long long x = std::strtoull(p, &end, base);
        if (*end || end == p) I.raise("ValueError", "niepoprawny literał int o podstawie " + std::to_string(base) + ": " + I.repr(v));
        if (errno == ERANGE || x > (unsigned long long)INT64_MAX + (neg ? 1 : 0))
            return parseBigInt(std::string(neg ? "-" : "") + p, base);   // dowolna precyzja
        return Value::integer(neg ? (int64_t)(0 - x) : (int64_t)x);
    }
    if (isKind(v, Kind::Instance)) {
        int n = N("__int__");
        if (I.hasMethod(v, n)) { Args b; return I.callMethod(v, n, b); }
    }
    I.raise("TypeError", "nie można zamienić '" + I.typeName(v) + "' na int");
}

static Value ctorFloat(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "float");
    if (a.pos.empty()) return Value::flt(0);
    const Value& v = a.pos[0];
    if (v.isNum()) return Value::flt(v.num());
    if (isKind(v, Kind::BigInt)) return Value::flt(bigToDouble(v));
    if (isKind(v, Kind::Str)) {
        std::string s = as<StrObj>(v)->s;
        size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
        if (b == std::string::npos) I.raise("ValueError", "niepoprawny literał float: ''");
        s = s.substr(b, e - b + 1);
        std::string low = strLower(s);
        if (low == "inf" || low == "+inf" || low == "infinity") return Value::flt(INFINITY);
        if (low == "-inf" || low == "-infinity") return Value::flt(-INFINITY);
        if (low == "nan") return Value::flt(NAN);
        s.erase(std::remove(s.begin(), s.end(), '_'), s.end());
        char* end;
        double d = std::strtod(s.c_str(), &end);
        if (*end || end == s.c_str()) I.raise("ValueError", "niepoprawny literał float: " + I.repr(v));
        return Value::flt(d);
    }
    if (isKind(v, Kind::Instance)) {
        int n = N("__float__");
        if (I.hasMethod(v, n)) { Args b; return I.callMethod(v, n, b); }
    }
    I.raise("TypeError", "nie można zamienić '" + I.typeName(v) + "' na float");
}

static Value ctorStr(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "str");
    return a.pos.empty() ? mkStr("") : mkStr(I.str(a.pos[0]));
}
static Value ctorBool(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "bool");
    return Value::boolean(!a.pos.empty() && I.truthy(a.pos[0]));
}
static Value ctorList(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "list");
    return a.pos.empty() ? mkList() : mkList(I.toVector(a.pos[0]));
}
static Value ctorTuple(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "tuple");
    return a.pos.empty() ? mkTuple() : mkTuple(I.toVector(a.pos[0]));
}
static Value ctorDict(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "dict");
    auto d = makeObj<DictObj>();
    if (!a.pos.empty()) {
        if (isKind(a.pos[0], Kind::Dict)) as<DictObj>(a.pos[0])->each([&](const Value& k, const Value& v) { d->set(k, v); });
        else for (auto& p : I.toVector(a.pos[0])) {
            auto kv = I.toVector(p);
            if (kv.size() != 2) I.raise("ValueError", "dict() wymaga par (klucz, wartość)");
            I.hashValue(kv[0]);
            d->set(kv[0], kv[1]);
        }
    }
    for (auto& kv : a.kw) d->set(mkStr(nameOf(kv.first)), kv.second);
    return Value::obj(d);
}
static Value ctorSet(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "set");
    auto s = makeObj<SetObj>();
    if (!a.pos.empty()) for (auto& x : I.toVector(a.pos[0])) { I.hashValue(x); s->d.set(x, Value()); }
    return Value::obj(s);
}
static Value ctorRange(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 3, "range");
    int64_t lo = 0, hi, st = 1;
    if (a.pos.size() == 1) hi = argInt(I, a, 0, "range");
    else { lo = argInt(I, a, 0, "range"); hi = argInt(I, a, 1, "range"); if (a.pos.size() == 3) st = argInt(I, a, 2, "range"); }
    if (st == 0) I.raise("ValueError", "range(): krok nie może być zerem");
    return Value::obj(makeObj<RangeObj>(lo, hi, st));
}
static Value ctorType(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "type");
    const Value& v = a.pos[0];
    if (isKind(v, Kind::Instance)) return Value::obj(as<InstanceObj>(v)->clsRef);
    // List<int>(), Dict<str, int>(), Set<str>() -> typ specjalizowany (nie gołe list / dict / set)
    std::vector<TagRef> tags;
    if (isKind(v, Kind::List) && as<ListObj>(v)->elem) tags = {as<ListObj>(v)->elem};
    else if (isKind(v, Kind::Set) && as<SetObj>(v)->elem) tags = {as<SetObj>(v)->elem};
    else if (isKind(v, Kind::Dict) && as<DictObj>(v)->keyT) tags = {as<DictObj>(v)->keyT, as<DictObj>(v)->valT};
    bool typed = !tags.empty();
    for (auto& t : tags) if (!t || t->env != tags[0]->env) typed = false;
    if (typed) {
        bool allAny = true;
        for (auto& t : tags) if (t->canon != "any") allAny = false;
        if (!allAny) {
            std::vector<TypeNode*> targs;
            for (auto& t : tags) targs.push_back(t->type);
            return I.specialize(classValue(I, I.typeOf(v)), targs, tags[0]->env);
        }
    }
    return classValue(I, I.typeOf(v));
}
static Value ctorObject(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "object");
    return Value::obj(makeObj<InstanceObj>(I.cls("object"), self.o));
}
static Value ctorNoInstance(Interp& I, Value self, Args&) {
    I.raise("TypeError", "nie można bezpośrednio tworzyć obiektów typu '" + as<ClassObj>(self)->name + "'");
}

// ======================================================================= wyjątki
static Value excInit(Interp& I, Value self, Args& a) {
    auto* inst = as<InstanceObj>(self);
    inst->setField(N("args"), mkTuple(a.pos));
    std::string msg;
    if (a.pos.size() == 1) msg = I.str(a.pos[0]);
    else if (a.pos.size() > 1) msg = I.repr(mkTuple(a.pos));
    inst->setField(N("message"), mkStr(msg));
    for (auto& kv : a.kw) inst->setField(kv.first, kv.second);
    return Value();
}
static Value excGroupInit(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "ExceptionGroup");
    auto* inst = as<InstanceObj>(self);
    inst->setField(N("message"), mkStr(I.str(a.pos[0])));
    inst->setField(N("exceptions"), mkList(I.toVector(a.pos[1])));
    inst->setField(N("args"), mkTuple(a.pos));
    return Value();
}

// ======================================================================= funkcje wbudowane
static void writeOut(const std::string& s, std::FILE* f = stdout) {
    if (g_outputHook) { g_outputHook(s, f == stderr); return; }
    std::fwrite(s.data(), 1, s.size(), f);
}

static Value bPrint(Interp& I, Value, Args& a) {
    Value sepV = kwOr(a, "sep", mkStr(" ")), endV = kwOr(a, "end", mkStr("\n"));
    std::string sep = sepV.isNone() ? " " : I.str(sepV), end = endV.isNone() ? "\n" : I.str(endV);
    std::FILE* out = stdout;
    if (const Value* f = a.getKw(N("file"))) {
        if (isKind(*f, Kind::Str) && as<StrObj>(*f)->s == "stderr") out = stderr;
    }
    std::string line;
    for (size_t i = 0; i < a.pos.size(); i++) {
        if (i) line += sep;
        line += I.str(a.pos[i]);
    }
    line += end;
    if (const Value* f = a.getKw(N("file"))) if (writeToFileObject(I, *f, line)) return Value();
    writeOut(line, out);
    if (I.truthy(kwOr(a, "flush", Value::boolean(false)))) std::fflush(out);
    return Value();
}

static Value bInput(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "input");
    if (g_inputHook) {
        std::string line;
        if (!g_inputHook(a.pos.empty() ? "" : I.str(a.pos[0]), line)) I.raise("EOFError", "koniec danych wejściowych");
        return mkStr(line);
    }
    if (g_outputHook) I.raise("RuntimeError", "input() nie jest dostępne w debugerze VS Code — uruchom skrypt w terminalu");
    if (!a.pos.empty()) writeOut(I.str(a.pos[0]));
    std::fflush(stdout);
    std::string line;
    int c;
    bool any = false;
    while ((c = std::fgetc(stdin)) != EOF) {
        any = true;
        if (c == '\n') break;
        line += (char)c;
    }
    if (!any) I.raise("EOFError", "koniec danych wejściowych");
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return mkStr(line);
}

static Value bLen(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "len"); return Value::integer(I.length(a.pos[0])); }

// next(generator[, domyślna]) — następna wartość generatora
static Value bNext(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "next");
    if (!isKind(a.pos[0], Kind::Generator)) I.raise("TypeError", "next(): oczekiwano generatora, nie '" + I.typeName(a.pos[0]) + "'");
    Value out;
    if (I.genNext(as<GeneratorObj>(a.pos[0]), Value(), out)) return out;
    if (a.pos.size() > 1) return a.pos[1];
    I.raise("StopIteration", "generator '" + as<GeneratorObj>(a.pos[0])->name + "' się zakończył");
}
static Value genSend(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "send");
    Value out;
    if (I.genNext(as<GeneratorObj>(self), a.pos[0], out)) return out;
    I.raise("StopIteration", "generator się zakończył");
}
static Value genClose(Interp&, Value self, Args&) { as<GeneratorObj>(self)->finished = true; return Value(); }

static Value bAbs(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "abs");
    const Value& v = a.pos[0];
    if (v.isInt() || isKind(v, Kind::BigInt)) return bigAbs(v);
    if (v.isBool()) return Value::integer(v.b);
    if (v.isFloat()) return Value::flt(std::fabs(v.f));
    if (isComplex(v)) return Value::flt(complexAbs(v));
    if (isKind(v, Kind::Matrix)) return matrixPart(I, v, 'a');   // moduł, także dla macierzy zespolonych
    int n = N("__abs__");
    if (I.hasMethod(v, n)) { Args b; return I.callMethod(v, n, b); }
    I.raise("TypeError", "abs() nie obsługuje typu '" + I.typeName(v) + "'");
}

static Value minMax(Interp& I, Args& a, bool isMin) {
    const char* fn = isMin ? "min" : "max";
    if (a.pos.empty()) I.raise("TypeError", std::string(fn) + "() wymaga argumentów");
    std::vector<Value> items = a.pos.size() == 1 ? I.toVector(a.pos[0]) : a.pos;
    Value key = kwOr(a, "key");
    if (items.empty()) {
        if (const Value* d = a.getKw(N("default"))) return *d;
        I.raise("ValueError", std::string(fn) + "() pustej sekwencji");
    }
    Value best = items[0], bk = key.isNone() ? best : I.call1(key, best);
    for (size_t i = 1; i < items.size(); i++) {
        Value k = key.isNone() ? items[i] : I.call1(key, items[i]);
        int c = I.compare(k, bk);
        if (isMin ? c < 0 : c > 0) { best = items[i]; bk = k; }
    }
    return best;
}
static Value bMin(Interp& I, Value, Args& a) { return minMax(I, a, true); }
static Value bMax(Interp& I, Value, Args& a) { return minMax(I, a, false); }

static Value bSum(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "sum");
    Value acc = a.pos.size() > 1 ? a.pos[1] : kwOr(a, "start", Value::integer(0));
    I.iterate(a.pos[0], [&](const Value& x) { acc = I.binop(OP_ADD, acc, x); return true; });
    return acc;
}

static Value sortedImpl(Interp& I, std::vector<Value> items, const Value& key, bool reverse) {
    std::vector<Value> keys;
    if (!key.isNone()) { keys.reserve(items.size()); for (auto& x : items) keys.push_back(I.call1(key, x)); }
    auto& ks = key.isNone() ? items : keys;
    if (std::all_of(ks.begin(), ks.end(), [](const Value& k) { return k.isInt(); })) {   // same liczby całkowite
        std::vector<std::pair<int64_t, size_t>> v(items.size());
        for (size_t i = 0; i < v.size(); i++) v[i] = {ks[i].i, i};
        if (reverse) std::stable_sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.first > y.first; });
        else std::stable_sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.first < y.first; });
        std::vector<Value> out;
        out.reserve(v.size());
        for (auto& p : v) out.push_back(std::move(items[p.second]));
        return mkList(std::move(out));
    }
    std::vector<size_t> idx(items.size());
    std::iota(idx.begin(), idx.end(), 0);
    std::stable_sort(idx.begin(), idx.end(), [&](size_t x, size_t y) {
        int c = I.compare(ks[x], ks[y]);
        return reverse ? c > 0 : c < 0;
    });
    std::vector<Value> out;
    out.reserve(items.size());
    for (size_t i : idx) out.push_back(items[i]);
    return mkList(out);
}
static Value bSorted(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "sorted");
    return sortedImpl(I, I.toVector(a.pos[0]), kwOr(a, "key"), I.truthy(kwOr(a, "reverse", Value::boolean(false))));
}
static Value bReversed(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "reversed");
    auto v = I.toVector(a.pos[0]);
    std::reverse(v.begin(), v.end());
    return mkList(v);
}
static Value bEnumerate(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "enumerate");
    int64_t start = a.pos.size() > 1 ? argInt(I, a, 1, "enumerate") : kwOr(a, "start", Value::integer(0)).i;
    std::vector<Value> out;
    I.iterate(a.pos[0], [&](const Value& x) { out.push_back(mkTuple({Value::integer(start++), x})); return true; });
    return mkList(out);
}
static Value bZip(Interp& I, Value, Args& a) {
    std::vector<std::vector<Value>> cols;
    size_t n = SIZE_MAX;
    for (auto& v : a.pos) { cols.push_back(I.toVector(v)); n = std::min(n, cols.back().size()); }
    std::vector<Value> out;
    if (cols.empty()) return mkList();
    for (size_t i = 0; i < n; i++) {
        std::vector<Value> row;
        for (auto& c : cols) row.push_back(c[i]);
        out.push_back(mkTuple(row));
    }
    return mkList(out);
}
static Value bMap(Interp& I, Value, Args& a) {
    argCount(I, a, 2, SIZE_MAX, "map");
    if (a.pos.size() == 2) {
        std::vector<Value> out;
        I.iterate(a.pos[1], [&](const Value& x) { out.push_back(I.call1(a.pos[0], x)); return true; });
        return mkList(out);
    }
    std::vector<std::vector<Value>> cols;
    size_t n = SIZE_MAX;
    for (size_t i = 1; i < a.pos.size(); i++) { cols.push_back(I.toVector(a.pos[i])); n = std::min(n, cols.back().size()); }
    std::vector<Value> out;
    for (size_t i = 0; i < n; i++) {
        Args c;
        for (auto& col : cols) c.pos.push_back(col[i]);
        out.push_back(I.call(a.pos[0], c));
    }
    return mkList(out);
}
static Value bFilter(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "filter");
    std::vector<Value> out;
    I.iterate(a.pos[1], [&](const Value& x) {
        if (a.pos[0].isNone() ? I.truthy(x) : I.truthy(I.call1(a.pos[0], x))) out.push_back(x);
        return true;
    });
    return mkList(out);
}
static Value bAny(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "any");
    bool r = false;
    I.iterate(a.pos[0], [&](const Value& x) { if (I.truthy(x)) { r = true; return false; } return true; });
    return Value::boolean(r);
}
static Value bAll(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "all");
    bool r = true;
    I.iterate(a.pos[0], [&](const Value& x) { if (!I.truthy(x)) { r = false; return false; } return true; });
    return Value::boolean(r);
}
static Value bRound(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "round");
    const Value& v = a.pos[0];
    Value nd = a.pos.size() > 1 ? a.pos[1] : kwOr(a, "ndigits");
    if (v.isInt() || v.isBool()) {
        int64_t x = v.isInt() ? v.i : v.b;
        if (nd.isNone() || nd.i >= 0) return Value::integer(x);
        int64_t m = 1;
        for (int64_t k = 0; k < -nd.i && m < (int64_t)1e18; k++) m *= 10;
        double r = std::nearbyint((double)x / (double)m) * (double)m;
        return Value::integer((int64_t)r);
    }
    double d = argNum(I, a, 0, "round");
    if (nd.isNone()) {
        double r = std::nearbyint(d);
        if (std::isnan(r) || std::isinf(r)) I.raise("ValueError", "nie można zaokrąglić " + fmtFloat(d) + " do int");
        return Value::integer((int64_t)r);
    }
    double m = std::pow(10.0, (double)nd.i);
    double r = std::nearbyint(d * m) / m;
    // korekta: wybierz najbliższą reprezentację dziesiętną
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", (int)std::max<int64_t>(0, nd.i), d);
    double alt = std::strtod(buf, nullptr);
    if (std::fabs(alt - d) <= std::fabs(r - d)) r = alt;
    return Value::flt(r);
}
static Value bPow(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "pow");
    if (a.pos.size() == 3) {
        int64_t b = argInt(I, a, 0, "pow"), e = argInt(I, a, 1, "pow"), m = argInt(I, a, 2, "pow");
        if (m == 0) I.raise("ValueError", "pow(): moduł nie może być zerem");
        if (e < 0) I.raise("ValueError", "pow(): ujemny wykładnik z modułem");
        uint64_t r = 1 % (uint64_t)std::llabs(m), base = (uint64_t)(((b % m) + m) % m);
        uint64_t mm = (uint64_t)std::llabs(m);
        auto mulmod = [&](uint64_t x, uint64_t y) {
            uint64_t res = 0; x %= mm;
            while (y) { if (y & 1) res = (res + x) % mm; x = (x * 2) % mm; y >>= 1; }
            return res;
        };
        while (e > 0) { if (e & 1) r = mulmod(r, base); base = mulmod(base, base); e >>= 1; }
        return Value::integer((int64_t)r);
    }
    return I.binop(OP_POW, a.pos[0], a.pos[1]);
}
static Value bDivmod(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "divmod");
    return mkTuple({I.binop(OP_FLOORDIV, a.pos[0], a.pos[1]), I.binop(OP_MOD, a.pos[0], a.pos[1])});
}
static Value bOrd(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "ord");
    auto cps = utf8Decode(argStr(I, a, 0, "ord"));
    if (cps.size() != 1) I.raise("TypeError", "ord() wymaga pojedynczego znaku");
    return Value::integer(cps[0]);
}
static Value bChr(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "chr");
    int64_t c = argInt(I, a, 0, "chr");
    if (c < 0 || c > 0x10FFFF) I.raise("ValueError", "chr(): wartość poza zakresem Unicode");
    std::string s; utf8Append(s, (uint32_t)c); return mkStr(s);
}
static Value radix(Interp& I, Args& a, const char* fn, const char* spec, const char* prefix) {
    argCount(I, a, 1, 1, fn);
    int64_t v = argInt(I, a, 0, fn);
    std::string body = I.format(Value::integer(v < 0 ? -v : v), spec);
    return mkStr(std::string(v < 0 ? "-" : "") + prefix + body);
}
static Value bHex(Interp& I, Value, Args& a) { return radix(I, a, "hex", "x", "0x"); }
static Value bOct(Interp& I, Value, Args& a) { return radix(I, a, "oct", "o", "0o"); }
static Value bBin(Interp& I, Value, Args& a) { return radix(I, a, "bin", "b", "0b"); }
static Value bRepr(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "repr"); return mkStr(I.repr(a.pos[0])); }
static Value bHash(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "hash"); return Value::integer((int64_t)I.hashValue(a.pos[0])); }
static Value bId(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "id");
    const Value& v = a.pos[0];
    return Value::integer(v.isObj() ? (int64_t)(intptr_t)v.o.get() : (int64_t)I.hashValue(v));
}
static Value bCallable(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "callable"); return Value::boolean(I.isCallable(a.pos[0])); }
static Value bFormat(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "format");
    return mkStr(I.format(a.pos[0], a.pos.size() > 1 ? argStr(I, a, 1, "format") : ""));
}
static Value bIsinstance(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "isinstance");
    const Value& c = a.pos[1];
    if (isKind(c, Kind::Class)) return Value::boolean(I.isInstance(a.pos[0], as<ClassObj>(c)));
    if (isKind(c, Kind::Tuple)) {
        for (auto& x : as<TupleObj>(c)->items) if (isKind(x, Kind::Class) && I.isInstance(a.pos[0], as<ClassObj>(x))) return Value::boolean(true);
        return Value::boolean(false);
    }
    I.raise("TypeError", "isinstance(): drugi argument musi być typem lub krotką typów");
}
static Value bIssubclass(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "issubclass");
    if (!isKind(a.pos[0], Kind::Class) || !isKind(a.pos[1], Kind::Class)) I.raise("TypeError", "issubclass() wymaga typów");
    return Value::boolean(as<ClassObj>(a.pos[0])->isSubclassOf(as<ClassObj>(a.pos[1])));
}
static Value bGetattr(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "getattr");
    Value out;
    if (I.tryGetAttr(a.pos[0], intern(argStr(I, a, 1, "getattr")), out)) return out;
    if (a.pos.size() == 3) return a.pos[2];
    return I.getAttr(a.pos[0], intern(argStr(I, a, 1, "getattr")));
}
static Value bSetattr(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "setattr");
    I.setAttr(a.pos[0], intern(argStr(I, a, 1, "setattr")), a.pos[2]);
    return Value();
}
static Value bHasattr(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "hasattr");
    Value out;
    return Value::boolean(I.tryGetAttr(a.pos[0], intern(argStr(I, a, 1, "hasattr")), out));
}
static Value bOpen(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "open");
    std::string path = argStr(I, a, 0, "open");
    std::string mode = a.pos.size() > 1 ? argStr(I, a, 1, "open") : (kwOr(a, "mode").isNone() ? "r" : I.str(kwOr(a, "mode")));
    std::string cm;
    if (mode.find('r') != std::string::npos) cm = "rb";
    else if (mode.find('w') != std::string::npos) cm = "wb";
    else if (mode.find('a') != std::string::npos) cm = "ab";
    else I.raise("ValueError", "open(): niepoprawny tryb '" + mode + "'");
    if (mode.find('+') != std::string::npos) cm += "+";
    std::FILE* f = openFileUtf8(path, cm.c_str());
    if (!f) I.raise("FileNotFoundError", "nie można otworzyć pliku '" + path + "'");
    auto fo = makeObj<FileObj>();
    fo->fp = f;
    fo->path = path;
    fo->mode = mode;
    return Value::obj(fo);
}
static Value bExit(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "exit");
    int code = a.pos.empty() ? 0 : a.pos[0].isInt() ? (int)a.pos[0].i : (writeOut(I.str(a.pos[0]) + "\n", stderr), 1);
    std::fflush(stdout);
    throw ExitRequest{code};
}
static Value bAssert(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "assert");
    if (!I.truthy(a.pos[0])) I.raise("AssertionError", a.pos.size() > 1 ? I.str(a.pos[1]) : "asercja nie powiodła się");
    return Value();
}
static Value bGather(Interp& I, Value, Args& a) {
    return schedGather(I, a);
}
static Value bSuper(Interp& I, Value, Args&) {
    I.raise("RuntimeError", "w etapie 1 obsługiwana jest postać super().metoda(...)");
}
static Value bIter(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "iter");
    return I.makeQuery(a.pos[0]);
}

// dyrektywy kompilatora — w etapie 1 nie zmieniają zachowania funkcji
static Value directive(Interp& I, Value self, Args& a) {
    if (a.pos.size() == 1 && a.kw.empty() && I.isCallable(a.pos[0]) && !isKind(a.pos[0], Kind::Str)) return a.pos[0];
    // forma z argumentami: @jit(strict = true), @layout(c), @export("C")
    return mkBuiltin("directive", [](Interp& I2, Value, Args& b) -> Value {
        argCount(I2, b, 1, 1, "dekorator");
        return b.pos[0];
    });
}

// @cuda / @device: nie ma jeszcze kompilatora GPU, a liczenie po cichu na CPU byłoby mylące
static Value gpuDirective(Interp& I, Value, Args&) {
    I.raise("NotImplementedError", "@cuda: Axiom nie ma jeszcze kompilatora GPU, a funkcja nie może po cichu liczyć na CPU — "
                                   "usuń @cuda (interpreter) albo użyj @jit (kod natywny CPU)");
}

// moduły-zaślepki dla funkcji z późniejszych etapów
static Value notYet(Interp& I, Value self, Args&) {
    I.raise("NotImplementedError", I.str(self));
}

// ======================================================================= metody: str
#define METHOD(name) static Value name(Interp& I, Value self, Args& a)
#define S (as<StrObj>(self)->s)

static bool isSpaceCp(uint32_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v' || c == 0xA0; }

METHOD(sUpper) { argCount(I, a, 0, 0, "upper"); return mkStr(strUpper(S)); }
METHOD(sLower) { argCount(I, a, 0, 0, "lower"); return mkStr(strLower(S)); }
METHOD(sCapitalize) {
    auto cps = utf8Decode(strLower(S));
    if (!cps.empty()) cps[0] = utf8Decode(strUpper(utf8Encode(cps, 0, 1)))[0];
    return mkStr(utf8Encode(cps));
}
METHOD(sTitle) {
    auto cps = utf8Decode(S);
    std::string out;
    bool start = true;
    for (uint32_t c : cps) {
        std::string ch; utf8Append(ch, c);
        bool letter = c >= 0x80 || std::isalpha((int)c);
        out += letter ? (start ? strUpper(ch) : strLower(ch)) : ch;
        start = !letter;
    }
    return mkStr(out);
}
static Value stripImpl(Interp& I, const std::string& s, Args& a, bool left, bool right) {
    auto cps = utf8Decode(s);
    std::vector<uint32_t> chars;
    bool custom = !a.pos.empty() && !a.pos[0].isNone();
    if (custom) chars = utf8Decode(argStr(I, a, 0, "strip"));
    auto isStrip = [&](uint32_t c) { return custom ? std::find(chars.begin(), chars.end(), c) != chars.end() : isSpaceCp(c); };
    size_t b = 0, e = cps.size();
    if (left) while (b < e && isStrip(cps[b])) b++;
    if (right) while (e > b && isStrip(cps[e - 1])) e--;
    return mkStr(utf8Encode(cps, b, e));
}
METHOD(sStrip) { return stripImpl(I, S, a, true, true); }
METHOD(sLstrip) { return stripImpl(I, S, a, true, false); }
METHOD(sRstrip) { return stripImpl(I, S, a, false, true); }
METHOD(sSplit) {
    argCount(I, a, 0, 2, "split");
    Value sepV = a.pos.size() > 0 ? a.pos[0] : kwOr(a, "sep");
    int64_t maxs = a.pos.size() > 1 ? argInt(I, a, 1, "split") : (kwOr(a, "maxsplit").isInt() ? kwOr(a, "maxsplit").i : -1);
    std::vector<Value> out;
    const std::string& s = S;
    if (sepV.isNone()) {
        size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() && std::isspace((unsigned char)s[i])) i++;
            if (i >= s.size()) break;
            if (maxs >= 0 && (int64_t)out.size() == maxs) {
                size_t e = s.find_last_not_of(" \t\r\n\f\v");
                out.push_back(mkStr(s.substr(i, e - i + 1)));
                break;
            }
            size_t j = i;
            while (j < s.size() && !std::isspace((unsigned char)s[j])) j++;
            out.push_back(mkStr(s.substr(i, j - i)));
            i = j;
        }
        return mkList(out);
    }
    if (!isKind(sepV, Kind::Str)) I.raise("TypeError", "split(): separator musi być tekstem");
    const std::string& sep = as<StrObj>(sepV)->s;
    if (sep.empty()) I.raise("ValueError", "split(): pusty separator");
    size_t start = 0;
    for (;;) {
        if (maxs >= 0 && (int64_t)out.size() == maxs) break;
        size_t p = s.find(sep, start);
        if (p == std::string::npos) break;
        out.push_back(mkStr(s.substr(start, p - start)));
        start = p + sep.size();
    }
    out.push_back(mkStr(s.substr(start)));
    return mkList(out);
}
METHOD(sSplitlines) {
    std::vector<Value> out;
    const std::string& s = S;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\n' || s[i] == '\r') {
            out.push_back(mkStr(s.substr(start, i - start)));
            if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') i++;
            start = i + 1;
        }
    }
    if (start < s.size()) out.push_back(mkStr(s.substr(start)));
    return mkList(out);
}
METHOD(sJoin) {
    argCount(I, a, 1, 1, "join");
    std::string out;
    bool first = true;
    I.iterate(a.pos[0], [&](const Value& x) {
        if (!isKind(x, Kind::Str)) I.raise("TypeError", "join(): element typu '" + I.typeName(x) + "' nie jest tekstem");
        if (!first) out += S;
        first = false;
        out += as<StrObj>(x)->s;
        return true;
    });
    return mkStr(out);
}
METHOD(sReplace) {
    argCount(I, a, 2, 3, "replace");
    const std::string& from = argStr(I, a, 0, "replace");
    const std::string& to = argStr(I, a, 1, "replace");
    int64_t count = a.pos.size() > 2 ? argInt(I, a, 2, "replace") : -1;
    std::string s = S, out;
    if (from.empty()) {
        auto cps = utf8Decode(s);
        out = to;
        for (size_t i = 0; i < cps.size(); i++) { utf8Append(out, cps[i]); out += to; }
        return mkStr(out);
    }
    size_t start = 0;
    int64_t n = 0;
    for (;;) {
        size_t p = s.find(from, start);
        if (p == std::string::npos || (count >= 0 && n >= count)) break;
        out += s.substr(start, p - start) + to;
        start = p + from.size();
        n++;
    }
    out += s.substr(start);
    return mkStr(out);
}
static bool affix(Interp& I, const std::string& s, const Value& v, bool start) {
    auto test = [&](const std::string& x) {
        if (x.size() > s.size()) return false;
        return start ? s.compare(0, x.size(), x) == 0 : s.compare(s.size() - x.size(), x.size(), x) == 0;
    };
    if (isKind(v, Kind::Str)) return test(as<StrObj>(v)->s);
    if (isKind(v, Kind::Tuple)) { for (auto& x : as<TupleObj>(v)->items) if (isKind(x, Kind::Str) && test(as<StrObj>(x)->s)) return true; return false; }
    I.raise("TypeError", "startswith/endswith wymaga tekstu lub krotki tekstów");
}
// zakres [start, end) w punktach kodowych -> przesunięcia bajtowe
static void cpRange(Interp& I, const std::string& s, const Args& a, size_t first, const char* fn, size_t& lo, size_t& hi) {
    int64_t n = (int64_t)utf8Length(s), st = 0, en = n;
    if (a.pos.size() > first && !a.pos[first].isNone()) st = argInt(I, a, first, fn);
    if (a.pos.size() > first + 1 && !a.pos[first + 1].isNone()) en = argInt(I, a, first + 1, fn);
    if (st < 0) st += n;
    if (en < 0) en += n;
    st = std::max<int64_t>(0, std::min(st, n));
    en = std::max<int64_t>(st, std::min(en, n));
    auto off = [&](int64_t cp) {
        size_t i = 0;
        for (int64_t k = 0; k < cp && i < s.size(); k++) { i++; while (i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80) i++; }
        return i;
    };
    lo = off(st);
    hi = off(en);
}
METHOD(sStartswith) {
    argCount(I, a, 1, 3, "startswith");
    if (a.pos.size() == 1) return Value::boolean(affix(I, S, a.pos[0], true));
    size_t lo, hi; cpRange(I, S, a, 1, "startswith", lo, hi);
    return Value::boolean(affix(I, S.substr(lo, hi - lo), a.pos[0], true));
}
METHOD(sEndswith) {
    argCount(I, a, 1, 3, "endswith");
    if (a.pos.size() == 1) return Value::boolean(affix(I, S, a.pos[0], false));
    size_t lo, hi; cpRange(I, S, a, 1, "endswith", lo, hi);
    return Value::boolean(affix(I, S.substr(lo, hi - lo), a.pos[0], false));
}
static int64_t cpIndex(const std::string& s, size_t byteOff) { return (int64_t)utf8Length(s.substr(0, byteOff)); }
static size_t findIn(Interp& I, const std::string& s, const Args& a, const char* fn, bool reverse) {
    argCount(I, a, 1, 3, fn);
    const std::string& sub = argStr(I, a, 0, fn);
    size_t lo = 0, hi = s.size();
    if (a.pos.size() > 1) cpRange(I, s, a, 1, fn, lo, hi);
    if (sub.size() > hi - lo) return std::string::npos;
    if (reverse) {
        size_t p = s.rfind(sub, hi - sub.size());
        return p == std::string::npos || p < lo ? std::string::npos : p;
    }
    size_t p = s.find(sub, lo);
    return p == std::string::npos || p + sub.size() > hi ? std::string::npos : p;
}
METHOD(sFind) {
    size_t p = findIn(I, S, a, "find", false);
    return Value::integer(p == std::string::npos ? -1 : cpIndex(S, p));
}
METHOD(sRfind) {
    size_t p = findIn(I, S, a, "rfind", true);
    return Value::integer(p == std::string::npos ? -1 : cpIndex(S, p));
}
METHOD(sIndex) {
    size_t p = findIn(I, S, a, "index", false);
    if (p == std::string::npos) I.raise("ValueError", "nie znaleziono podciągu");
    return Value::integer(cpIndex(S, p));
}
METHOD(sCount) {
    argCount(I, a, 1, 1, "count");
    if (!isKind(a.pos[0], Kind::Str)) {
        bool found; return I.queryMethod(self, N("count"), a, found);
    }
    const std::string& sub = as<StrObj>(a.pos[0])->s;
    if (sub.empty()) return Value::integer((int64_t)utf8Length(S) + 1);
    int64_t n = 0;
    for (size_t p = S.find(sub); p != std::string::npos; p = S.find(sub, p + sub.size())) n++;
    return Value::integer(n);
}
template <class F> static Value charClass(const std::string& s, F f) {
    auto cps = utf8Decode(s);
    if (cps.empty()) return Value::boolean(false);
    for (uint32_t c : cps) if (!f(c)) return Value::boolean(false);
    return Value::boolean(true);
}
static bool isAlphaCp(uint32_t c) { return c < 0x80 ? std::isalpha((int)c) != 0 : (c >= 0xC0 && c != 0xD7 && c != 0xF7); }
METHOD(sIsdigit) { return charClass(S, [](uint32_t c) { return c >= '0' && c <= '9'; }); }
METHOD(sIsalpha) { return charClass(S, isAlphaCp); }
METHOD(sIsalnum) { return charClass(S, [](uint32_t c) { return isAlphaCp(c) || (c >= '0' && c <= '9'); }); }
METHOD(sIsspace) { return charClass(S, isSpaceCp); }
METHOD(sIsupper) { return Value::boolean(strUpper(S) == S && strLower(S) != S); }
METHOD(sIslower) { return Value::boolean(strLower(S) == S && strUpper(S) != S); }
static Value padImpl(Interp& I, const std::string& s, Args& a, char align, const char* fn) {
    argCount(I, a, 1, 2, fn);
    int64_t w = argInt(I, a, 0, fn);
    std::string fill = a.pos.size() > 1 ? argStr(I, a, 1, fn) : " ";
    if (utf8Length(fill) != 1) I.raise("TypeError", std::string(fn) + "(): znak wypełnienia musi mieć długość 1");
    return mkStr(I.format(mkStr(s), fill + std::string(1, align) + std::to_string(w)));
}
METHOD(sCenter) { return padImpl(I, S, a, '^', "center"); }
METHOD(sLjust) { return padImpl(I, S, a, '<', "ljust"); }
METHOD(sRjust) { return padImpl(I, S, a, '>', "rjust"); }
METHOD(sZfill) {
    argCount(I, a, 1, 1, "zfill");
    int64_t w = argInt(I, a, 0, "zfill");
    std::string s = S;
    std::string sign;
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) { sign = s.substr(0, 1); s = s.substr(1); }
    while ((int64_t)(utf8Length(s) + sign.size()) < w) s = "0" + s;
    return mkStr(sign + s);
}
METHOD(sRemoveprefix) {
    argCount(I, a, 1, 1, "removeprefix");
    const std::string& p = argStr(I, a, 0, "removeprefix");
    return mkStr(S.compare(0, p.size(), p) == 0 ? S.substr(p.size()) : S);
}
METHOD(sRemovesuffix) {
    argCount(I, a, 1, 1, "removesuffix");
    const std::string& p = argStr(I, a, 0, "removesuffix");
    return mkStr(p.size() <= S.size() && S.compare(S.size() - p.size(), p.size(), p) == 0 ? S.substr(0, S.size() - p.size()) : S);
}
METHOD(sPartition) {
    argCount(I, a, 1, 1, "partition");
    const std::string& sep = argStr(I, a, 0, "partition");
    size_t p = S.find(sep);
    if (p == std::string::npos) return mkTuple({mkStr(S), mkStr(""), mkStr("")});
    return mkTuple({mkStr(S.substr(0, p)), mkStr(sep), mkStr(S.substr(p + sep.size()))});
}
METHOD(sFormat) {
    // "{} {0} {nazwa:>5}".format(...)
    const std::string& s = S;
    std::string out;
    size_t autoIdx = 0;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == '{' && i + 1 < s.size() && s[i + 1] == '{') { out += '{'; i++; continue; }
        if (c == '}' && i + 1 < s.size() && s[i + 1] == '}') { out += '}'; i++; continue; }
        if (c != '{') { out += c; continue; }
        size_t j = s.find('}', i);
        if (j == std::string::npos) I.raise("ValueError", "format(): niezamknięte '{'");
        std::string field = s.substr(i + 1, j - i - 1), spec;
        size_t colon = field.find(':');
        if (colon != std::string::npos) { spec = field.substr(colon + 1); field = field.substr(0, colon); }
        char conv = 0;
        size_t bang = field.find('!');
        if (bang != std::string::npos) { conv = field[bang + 1]; field = field.substr(0, bang); }
        Value v;
        if (field.empty()) { if (autoIdx >= a.pos.size()) I.raise("IndexError", "format(): za mało argumentów"); v = a.pos[autoIdx++]; }
        else if (std::isdigit((unsigned char)field[0])) {
            size_t k = std::stoul(field);
            if (k >= a.pos.size()) I.raise("IndexError", "format(): brak argumentu " + field);
            v = a.pos[k];
        } else {
            size_t dot = field.find('.');
            std::string base = field.substr(0, dot);
            const Value* kv = a.getKw(intern(base));
            if (!kv) I.raise("KeyError", base);
            v = *kv;
            while (dot != std::string::npos) {
                size_t nd = field.find('.', dot + 1);
                v = I.getAttr(v, intern(field.substr(dot + 1, nd == std::string::npos ? std::string::npos : nd - dot - 1)));
                dot = nd;
            }
        }
        if (conv == 'r') v = mkStr(I.repr(v));
        out += I.format(v, spec);
        i = j;
    }
    return mkStr(out);
}
METHOD(sEncode) { return strEncode(I, S, a); }

// ======================================================================= metody: list
#define L (as<ListObj>(self)->items)
#define LTAG (as<ListObj>(self)->elem)
METHOD(lAppend) { argCount(I, a, 1, 1, "append"); L.push_back(I.checkElem(LTAG, a.pos[0], "element List")); return Value(); }
METHOD(lExtend) {
    argCount(I, a, 1, 1, "extend");
    auto v = I.toVector(a.pos[0]);
    for (auto& x : v) x = I.checkElem(LTAG, x, "element List");
    L.insert(L.end(), v.begin(), v.end());
    return Value();
}
METHOD(lInsert) {
    argCount(I, a, 2, 2, "insert");
    int64_t i = argInt(I, a, 0, "insert"), n = (int64_t)L.size();
    if (i < 0) i += n;
    i = std::clamp<int64_t>(i, 0, n);
    L.insert(L.begin() + i, I.checkElem(LTAG, a.pos[1], "element List"));
    return Value();
}
METHOD(lPop) {
    argCount(I, a, 0, 1, "pop");
    if (L.empty()) I.raise("IndexError", "pop() z pustej listy");
    int64_t n = (int64_t)L.size(), i = a.pos.empty() ? n - 1 : argInt(I, a, 0, "pop");
    if (i < 0) i += n;
    if (i < 0 || i >= n) I.raise("IndexError", "pop(): indeks poza zakresem");
    Value v = L[i];
    L.erase(L.begin() + i);
    return v;
}
METHOD(lRemove) {
    argCount(I, a, 1, 1, "remove");
    for (size_t i = 0; i < L.size(); i++) if (I.equals(L[i], a.pos[0])) { L.erase(L.begin() + i); return Value(); }
    I.raise("ValueError", "remove(): elementu nie ma na liście");
}
METHOD(lClear) { L.clear(); return Value(); }
METHOD(lIndex) {
    argCount(I, a, 1, 1, "index");
    for (size_t i = 0; i < L.size(); i++) if (I.equals(L[i], a.pos[0])) return Value::integer((int64_t)i);
    I.raise("ValueError", I.repr(a.pos[0]) + " nie występuje na liście");
}
METHOD(lCount) {
    argCount(I, a, 0, 1, "count");
    if (a.pos.empty() || I.isCallable(a.pos[0])) { bool f; return I.queryMethod(self, N("count"), a, f); }
    int64_t n = 0;
    for (auto& x : L) if (I.equals(x, a.pos[0])) n++;
    return Value::integer(n);
}
METHOD(lSort) {
    argCount(I, a, 0, 0, "sort");
    Value r = sortedImpl(I, L, kwOr(a, "key"), I.truthy(kwOr(a, "reverse", Value::boolean(false))));
    L = as<ListObj>(r)->items;
    return Value();
}
METHOD(lReverse) { std::reverse(L.begin(), L.end()); return Value(); }
METHOD(lCopy) { Value c = mkList(L); as<ListObj>(c)->elem = LTAG; return c; }

METHOD(tIndex) {
    auto& t = as<TupleObj>(self)->items;
    argCount(I, a, 1, 1, "index");
    for (size_t i = 0; i < t.size(); i++) if (I.equals(t[i], a.pos[0])) return Value::integer((int64_t)i);
    I.raise("ValueError", "element nie występuje w krotce");
}
METHOD(tCount) {
    auto& t = as<TupleObj>(self)->items;
    argCount(I, a, 0, 1, "count");
    if (a.pos.empty() || I.isCallable(a.pos[0])) { bool f; return I.queryMethod(self, N("count"), a, f); }
    int64_t n = 0;
    for (auto& x : t) if (I.equals(x, a.pos[0])) n++;
    return Value::integer(n);
}

// ======================================================================= metody: dict
#define D (as<DictObj>(self))
METHOD(dGet) {
    argCount(I, a, 1, 2, "get");
    Value* v = D->find(a.pos[0]);
    return v ? *v : (a.pos.size() > 1 ? a.pos[1] : Value());
}
METHOD(dKeys) { std::vector<Value> o; D->each([&](const Value& k, const Value&) { o.push_back(k); }); return mkList(o); }
METHOD(dValues) { std::vector<Value> o; D->each([&](const Value&, const Value& v) { o.push_back(v); }); return mkList(o); }
METHOD(dItems) { std::vector<Value> o; D->each([&](const Value& k, const Value& v) { o.push_back(mkTuple({k, v})); }); return mkList(o); }
METHOD(dPop) {
    argCount(I, a, 1, 2, "pop");
    Value* v = D->find(a.pos[0]);
    if (!v) { if (a.pos.size() > 1) return a.pos[1]; I.raise("KeyError", I.repr(a.pos[0])); }
    Value r = *v;
    D->erase(a.pos[0]);
    return r;
}
METHOD(dSetdefault) {
    argCount(I, a, 1, 2, "setdefault");
    Value* v = D->find(a.pos[0]);
    if (v) return *v;
    I.hashValue(a.pos[0]);
    I.checkElem(D->keyT, a.pos[0], "klucz Dict");
    Value d = I.checkElem(D->valT, a.pos.size() > 1 ? a.pos[1] : Value(), "wartość Dict");
    D->set(a.pos[0], d);
    return d;
}
METHOD(dUpdate) {
    argCount(I, a, 0, 1, "update");
    if (!a.pos.empty()) {
        Args b; b.pos.push_back(a.pos[0]);
        Value other = ctorDict(I, Value(), b);
        as<DictObj>(other)->each([&](const Value& k, const Value& v) {
            I.checkElem(D->keyT, k, "klucz Dict");
            D->set(k, I.checkElem(D->valT, v, "wartość Dict"));
        });
    }
    for (auto& kv : a.kw) {
        Value k = mkStr(nameOf(kv.first));
        I.checkElem(D->keyT, k, "klucz Dict");
        D->set(k, I.checkElem(D->valT, kv.second, "wartość Dict"));
    }
    return Value();
}
METHOD(dClear) { D->clear(); return Value(); }
METHOD(dCopy) {
    auto d = makeObj<DictObj>();
    D->each([&](const Value& k, const Value& v) { d->set(k, v); });
    d->keyT = D->keyT; d->valT = D->valT;
    return Value::obj(d);
}

// ======================================================================= metody: set
#define SD (&as<SetObj>(self)->d)
#define STAG (as<SetObj>(self)->elem)
METHOD(stAdd) { argCount(I, a, 1, 1, "add"); I.checkElem(STAG, a.pos[0], "element Set"); I.hashValue(a.pos[0]); SD->set(a.pos[0], Value()); return Value(); }
METHOD(stRemove) { argCount(I, a, 1, 1, "remove"); if (!SD->erase(a.pos[0])) I.raise("KeyError", I.repr(a.pos[0])); return Value(); }
METHOD(stDiscard) { argCount(I, a, 1, 1, "discard"); SD->erase(a.pos[0]); return Value(); }
METHOD(stPop) {
    Value r;
    bool got = false;
    SD->each([&](const Value& k, const Value&) { if (!got) { r = k; got = true; } });
    if (!got) I.raise("KeyError", "pop() z pustego zbioru");
    SD->erase(r);
    return r;
}
METHOD(stClear) { SD->clear(); return Value(); }
METHOD(stCopy) { auto s = makeObj<SetObj>(); SD->each([&](const Value& k, const Value&) { s->d.set(k, Value()); }); s->elem = STAG; return Value::obj(s); }
static Value setOp(Interp& I, Value self, Args& a, int op) {
    Value acc = self;
    for (auto& x : a.pos) {
        Args b; b.pos.push_back(x);
        acc = I.binop(op, acc, isKind(x, Kind::Set) ? x : ctorSet(I, Value(), b));
    }
    return (acc.isObj() && acc.o == self.o) ? stCopy(I, self, a) : acc;
}
METHOD(stUnion) { return setOp(I, self, a, OP_BOR); }
METHOD(stIntersection) { return setOp(I, self, a, OP_BAND); }
METHOD(stDifference) { return setOp(I, self, a, OP_SUB); }
METHOD(stSymdiff) { return setOp(I, self, a, OP_BXOR); }
METHOD(stUpdate) {
    for (auto& x : a.pos) for (auto& v : I.toVector(x)) { I.checkElem(STAG, v, "element Set"); I.hashValue(v); SD->set(v, Value()); }
    return Value();
}
METHOD(stIssubset) {
    argCount(I, a, 1, 1, "issubset");
    bool ok = true;
    SD->each([&](const Value& k, const Value&) { if (ok && !I.contains(a.pos[0], k)) ok = false; });
    return Value::boolean(ok);
}
METHOD(stIssuperset) {
    argCount(I, a, 1, 1, "issuperset");
    bool ok = true;
    I.iterate(a.pos[0], [&](const Value& x) { if (!SD->find(x)) { ok = false; return false; } return true; });
    return Value::boolean(ok);
}

// ======================================================================= metody: plik, zadanie, liczby
#define F (as<FileObj>(self))
static void needOpen(Interp& I, FileObj* f) { if (!f->fp) I.raise("ValueError", "operacja na zamkniętym pliku"); }
static std::string normalizeNewlines(std::string s) {
    std::string o; o.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) { if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') continue; o += s[i]; }
    return o;
}
METHOD(fRead) {
    needOpen(I, F);
    std::string out;
    int64_t n = a.pos.empty() ? -1 : argInt(I, a, 0, "read");
    char buf[65536];
    size_t got;
    while ((n < 0 || (int64_t)out.size() < n) &&
           (got = std::fread(buf, 1, n < 0 ? sizeof buf : std::min<size_t>(sizeof buf, (size_t)(n - out.size())), F->fp)) > 0)
        out.append(buf, got);
    if (F->mode.find('b') != std::string::npos) return mkBytes(out);   // tryb binarny: bytes
    return mkStr(normalizeNewlines(out));
}
METHOD(fReadline) {
    needOpen(I, F);
    std::string line;
    int c;
    while ((c = std::fgetc(F->fp)) != EOF) { line += (char)c; if (c == '\n') break; }
    return mkStr(normalizeNewlines(line));
}
METHOD(fReadlines) {
    needOpen(I, F);
    std::vector<Value> out;
    I.iterate(self, [&](const Value& l) { out.push_back(mkStr(normalizeNewlines(as<StrObj>(l)->s))); return true; });
    return mkList(out);
}
METHOD(fWrite) {
    needOpen(I, F);
    argCount(I, a, 1, 1, "write");
    if (isKind(a.pos[0], Kind::Bytes)) {
        const std::string& d = as<BytesObj>(a.pos[0])->data;
        std::fwrite(d.data(), 1, d.size(), F->fp);
        return Value::integer((int64_t)d.size());
    }
    if (F->mode.find('b') != std::string::npos) I.raise("TypeError", "plik binarny: write() wymaga bytes, nie '" + I.typeName(a.pos[0]) + "'");
    std::string s = I.str(a.pos[0]);
    std::fwrite(s.data(), 1, s.size(), F->fp);
    return Value::integer((int64_t)utf8Length(s));
}
METHOD(fWritelines) {
    needOpen(I, F);
    I.iterate(a.pos.at(0), [&](const Value& x) { std::string s = I.str(x); std::fwrite(s.data(), 1, s.size(), F->fp); return true; });
    return Value();
}
METHOD(fClose) { if (F->fp) { std::fclose(F->fp); F->fp = nullptr; } return Value(); }
METHOD(fFlush) { if (F->fp) std::fflush(F->fp); return Value(); }

#define TASK_METHOD(fname, mname) METHOD(fname) { bool found; return taskMethod(I, self, mname, a, found); }
TASK_METHOD(taskJoin, "join")
TASK_METHOD(taskDone, "done")
TASK_METHOD(taskFailed, "failed")
TASK_METHOD(taskCancel, "cancel")
TASK_METHOD(taskException, "exception")

METHOD(fIsInteger) { return Value::boolean(std::floor(self.f) == self.f && std::isfinite(self.f)); }
METHOD(iBitLength) {
    uint64_t x = self.i < 0 ? (uint64_t)(-(self.i + 1)) + 1 : (uint64_t)self.i;
    int64_t n = 0; while (x) { n++; x >>= 1; }
    return Value::integer(n);
}

#undef S
#undef L
#undef D
#undef SD
#undef F

using MethodTable = std::unordered_map<int, NativeFn>;

static MethodTable makeTable(std::initializer_list<std::pair<const char*, NativeFn>> l) {
    MethodTable t;
    for (auto& p : l) t[intern(p.first)] = p.second;
    return t;
}

bool Interp::builtinMethod(const Value& obj, int name, NativeFn& out) {
    if (isKind(obj, Kind::Bytes)) return bytesMethod(name, out);
    if (isKind(obj, Kind::Matrix)) return matrixMethod(name, out);
    if (isKind(obj, Kind::Generator)) {
        if (name == N("send")) { out = genSend; return true; }
        if (name == N("close")) { out = genClose; return true; }
        return false;
    }
    static MethodTable strM = makeTable({
        {"upper", sUpper}, {"lower", sLower}, {"capitalize", sCapitalize}, {"title", sTitle}, {"strip", sStrip},
        {"lstrip", sLstrip}, {"rstrip", sRstrip}, {"split", sSplit}, {"splitlines", sSplitlines}, {"join", sJoin},
        {"replace", sReplace}, {"startswith", sStartswith}, {"endswith", sEndswith}, {"find", sFind},
        {"rfind", sRfind}, {"index", sIndex}, {"count", sCount}, {"isdigit", sIsdigit}, {"isnumeric", sIsdigit},
        {"isalpha", sIsalpha}, {"isalnum", sIsalnum}, {"isspace", sIsspace}, {"isupper", sIsupper},
        {"islower", sIslower}, {"center", sCenter}, {"ljust", sLjust}, {"rjust", sRjust}, {"zfill", sZfill},
        {"removeprefix", sRemoveprefix}, {"removesuffix", sRemovesuffix}, {"partition", sPartition},
        {"format", sFormat}, {"encode", sEncode},
    });
    static MethodTable listM = makeTable({
        {"append", lAppend}, {"extend", lExtend}, {"insert", lInsert}, {"pop", lPop}, {"remove", lRemove},
        {"clear", lClear}, {"index", lIndex}, {"count", lCount}, {"sort", lSort}, {"reverse", lReverse}, {"copy", lCopy},
    });
    static MethodTable tupleM = makeTable({{"index", tIndex}, {"count", tCount}});
    static MethodTable dictM = makeTable({
        {"get", dGet}, {"keys", dKeys}, {"values", dValues}, {"items", dItems}, {"pop", dPop},
        {"setdefault", dSetdefault}, {"update", dUpdate}, {"clear", dClear}, {"copy", dCopy},
    });
    static MethodTable setM = makeTable({
        {"add", stAdd}, {"remove", stRemove}, {"discard", stDiscard}, {"pop", stPop}, {"clear", stClear},
        {"copy", stCopy}, {"union", stUnion}, {"intersection", stIntersection}, {"difference", stDifference},
        {"symmetric_difference", stSymdiff}, {"update", stUpdate}, {"issubset", stIssubset}, {"issuperset", stIssuperset},
    });
    static MethodTable fileM = makeTable({
        {"read", fRead}, {"readline", fReadline}, {"readlines", fReadlines}, {"write", fWrite},
        {"writelines", fWritelines}, {"close", fClose}, {"flush", fFlush},
    });
    static MethodTable taskM = makeTable({{"join", taskJoin}, {"result", taskJoin}, {"done", taskDone}, {"failed", taskFailed}, {"cancel", taskCancel},
                                           {"exception", taskException}});
    static MethodTable floatM = makeTable({{"is_integer", fIsInteger}});
    static MethodTable intM = makeTable({{"bit_length", iBitLength}});
    const MethodTable* t = nullptr;
    if (obj.isFloat()) t = &floatM;
    else if (obj.isInt()) t = &intM;
    else if (obj.isObj()) {
        switch (obj.o->kind) {
            case Kind::Str: t = &strM; break;
            case Kind::List: t = &listM; break;
            case Kind::Tuple: t = &tupleM; break;
            case Kind::Dict: t = &dictM; break;
            case Kind::Set: t = &setM; break;
            case Kind::File: t = &fileM; break;
            case Kind::Task: t = &taskM; break;
            default: break;
        }
    }
    if (!t) return false;
    auto it = t->find(name);
    if (it == t->end()) return false;
    out = it->second;
    return true;
}

// ======================================================================= moduły wbudowane
static Value mathFn1(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, as<StrObj>(self)->s.c_str());
    const std::string& n = as<StrObj>(self)->s;
    if (isKind(a.pos[0], Kind::Matrix)) {   // funkcja elementowa na macierzy
        static const std::pair<const char*, double (*)(double)> fns[] = {
            {"sqrt", [](double x) { return std::sqrt(x); }}, {"sin", [](double x) { return std::sin(x); }},
            {"cos", [](double x) { return std::cos(x); }}, {"tan", [](double x) { return std::tan(x); }},
            {"asin", [](double x) { return std::asin(x); }}, {"acos", [](double x) { return std::acos(x); }},
            {"atan", [](double x) { return std::atan(x); }}, {"sinh", [](double x) { return std::sinh(x); }},
            {"cosh", [](double x) { return std::cosh(x); }}, {"tanh", [](double x) { return std::tanh(x); }},
            {"exp", [](double x) { return std::exp(x); }}, {"log10", [](double x) { return std::log10(x); }},
            {"log2", [](double x) { return std::log2(x); }}, {"fabs", [](double x) { return std::fabs(x); }},
            {"floor", [](double x) { return std::floor(x); }}, {"ceil", [](double x) { return std::ceil(x); }},
            {"trunc", [](double x) { return std::trunc(x); }}, {"degrees", [](double x) { return x * 57.29577951308232; }},
            {"radians", [](double x) { return x / 57.29577951308232; }},
        };
        for (auto& f : fns) if (n == f.first) return matrixMap(I, a.pos[0], f.second);
        I.raise("TypeError", n + "() nie obsługuje macierzy");
    }
    {
        Value cr;
        if (complexMath(I, n, a.pos[0], cr)) return cr;
    }
    double x = argNum(I, a, 0, as<StrObj>(self)->s.c_str());
    double r;
    if (n == "sqrt") { if (x < 0) I.raise("ValueError", "sqrt() z liczby ujemnej"); r = std::sqrt(x); }
    else if (n == "sin") r = std::sin(x); else if (n == "cos") r = std::cos(x); else if (n == "tan") r = std::tan(x);
    else if (n == "asin") r = std::asin(x); else if (n == "acos") r = std::acos(x); else if (n == "atan") r = std::atan(x);
    else if (n == "sinh") r = std::sinh(x); else if (n == "cosh") r = std::cosh(x); else if (n == "tanh") r = std::tanh(x);
    else if (n == "exp") r = std::exp(x);
    else if (n == "log10") { if (x <= 0) I.raise("ValueError", "log10() z liczby niedodatniej"); r = std::log10(x); }
    else if (n == "log2") { if (x <= 0) I.raise("ValueError", "log2() z liczby niedodatniej"); r = std::log2(x); }
    else if (n == "fabs") r = std::fabs(x);
    else if (n == "degrees") r = x * 180.0 / 3.14159265358979323846;
    else if (n == "radians") r = x * 3.14159265358979323846 / 180.0;
    else if (n == "floor" || n == "ceil" || n == "trunc") {
        double v = n == "floor" ? std::floor(x) : n == "ceil" ? std::ceil(x) : std::trunc(x);
        if (a.pos[0].isInt()) return a.pos[0];
        if (!std::isfinite(v)) I.raise("OverflowError", "nie można zamienić nieskończoności na int");
        return Value::integer((int64_t)v);
    }
    else if (n == "isnan") return Value::boolean(std::isnan(x));
    else if (n == "isinf") return Value::boolean(std::isinf(x));
    else if (n == "isfinite") return Value::boolean(std::isfinite(x));
    else I.raise("AttributeError", n);
    return Value::flt(r);
}
static Value mathLog(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "log");
    if (a.pos.size() == 1 && isKind(a.pos[0], Kind::Matrix)) return matrixMap(I, a.pos[0], [](double x) { return std::log(x); });
    if (a.pos.size() == 1) { Value cr; if (complexMath(I, "log", a.pos[0], cr)) return cr; }
    double x = argNum(I, a, 0, "log");
    if (x <= 0) I.raise("ValueError", "log() z liczby niedodatniej");
    if (a.pos.size() == 2) return Value::flt(std::log(x) / std::log(argNum(I, a, 1, "log")));
    return Value::flt(std::log(x));
}
static Value mathPow(Interp& I, Value, Args& a) { argCount(I, a, 2, 2, "pow"); return Value::flt(std::pow(argNum(I, a, 0, "pow"), argNum(I, a, 1, "pow"))); }
static Value mathAtan2(Interp& I, Value, Args& a) { argCount(I, a, 2, 2, "atan2"); return Value::flt(std::atan2(argNum(I, a, 0, "atan2"), argNum(I, a, 1, "atan2"))); }
static Value mathHypot(Interp& I, Value, Args& a) { double s = 0; for (size_t i = 0; i < a.pos.size(); i++) { double x = argNum(I, a, i, "hypot"); s += x * x; } return Value::flt(std::sqrt(s)); }
static Value mathIsqrt(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "isqrt");
    int64_t n = argInt(I, a, 0, "isqrt");
    if (n < 0) I.raise("ValueError", "isqrt() z liczby ujemnej");
    int64_t r = (int64_t)std::sqrt((double)n);
    while (r * r > n) r--;
    while ((r + 1) * (r + 1) <= n) r++;
    return Value::integer(r);
}
static Value bigAbsAny(const Value& v) { return isKind(v, Kind::BigInt) ? bigAbs(v) : Value::integer(v.i < 0 ? -v.i : v.i); }
static Value gcd2(Interp& I, Value x, Value y) {
    if (x.isInt() && y.isInt()) { int64_t g = std::gcd(x.i, y.i); return Value::integer(g < 0 ? -g : g); }
    x = bigAbsAny(x); y = bigAbsAny(y);
    while (I.truthy(y)) { Value r = I.binop(OP_MOD, x, y); x = y; y = r; }
    return x;
}
static void needInt(Interp& I, const Value& v, const char* fn) {
    if (!v.isInt() && !v.isBool() && !isKind(v, Kind::BigInt)) I.raise("TypeError", std::string(fn) + "(): argumenty muszą być liczbami całkowitymi, nie '" + I.typeName(v) + "'");
}
static Value mathGcd(Interp& I, Value, Args& a) {
    Value g = Value::integer(0);
    for (auto& v : a.pos) { needInt(I, v, "gcd"); g = gcd2(I, g, v.isBool() ? Value::integer(v.b) : v); }
    return g;
}
static Value mathLcm(Interp& I, Value, Args& a) {
    Value l = Value::integer(1);
    for (auto& v : a.pos) {
        needInt(I, v, "lcm");
        Value x = v.isBool() ? Value::integer(v.b) : v;
        if (!I.truthy(x)) return Value::integer(0);
        Value g = gcd2(I, l, x);
        l = bigAbsAny(I.binop(OP_MUL, I.binop(OP_FLOORDIV, l, g), x));
    }
    return l;
}
static Value mathFactorial(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "factorial");
    int64_t n = argInt(I, a, 0, "factorial");
    if (n < 0) I.raise("ValueError", "factorial() z liczby ujemnej");
    Value r = Value::integer(1);
    for (int64_t k = 2; k <= n; k++) r = I.binop(OP_MUL, r, Value::integer(k));
    return r;
}

static Value timeTime(Interp&, Value, Args&) {
    using namespace std::chrono;
    return Value::flt(duration<double>(system_clock::now().time_since_epoch()).count());
}
static Value timePerf(Interp&, Value, Args&) {
    using namespace std::chrono;
    return Value::flt(duration<double>(steady_clock::now().time_since_epoch()).count());
}
static Value timeSleep(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "sleep");
    std::fflush(stdout);
    schedSleep(I, argNum(I, a, 0, "sleep"));   // inne zadania działają w tym czasie
    return Value();
}

static Value rndRandom(Interp&, Value, Args&) { return Value::flt(std::uniform_real_distribution<double>(0.0, 1.0)(rng())); }
static Value rndRandint(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "randint");
    int64_t lo = argInt(I, a, 0, "randint"), hi = argInt(I, a, 1, "randint");
    if (lo > hi) I.raise("ValueError", "randint(): pusty zakres");
    return Value::integer(std::uniform_int_distribution<int64_t>(lo, hi)(rng()));
}
static Value rndUniform(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "uniform");
    double lo = argNum(I, a, 0, "uniform"), hi = argNum(I, a, 1, "uniform");
    return Value::flt(lo + (hi - lo) * std::uniform_real_distribution<double>(0.0, 1.0)(rng()));
}
static Value rndChoice(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "choice");
    auto v = I.toVector(a.pos[0]);
    if (v.empty()) I.raise("IndexError", "choice() z pustej sekwencji");
    return v[std::uniform_int_distribution<size_t>(0, v.size() - 1)(rng())];
}
static Value rndShuffle(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "shuffle");
    if (!isKind(a.pos[0], Kind::List)) I.raise("TypeError", "shuffle() wymaga listy");
    auto& it = as<ListObj>(a.pos[0])->items;
    std::shuffle(it.begin(), it.end(), rng());
    return Value();
}
static Value rndSeed(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "seed");
    rng().seed(a.pos.empty() ? std::random_device{}() : (uint64_t)I.hashValue(a.pos[0]));
    return Value();
}

static Value osGetenv(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "getenv");
    const char* v = std::getenv(argStr(I, a, 0, "getenv").c_str());
    if (!v) return a.pos.size() > 1 ? a.pos[1] : Value();
    return mkStr(v);
}
static Value osExists(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "exists");
    std::FILE* f = openFileUtf8(argStr(I, a, 0, "exists"), "rb");
    if (f) std::fclose(f);
    return Value::boolean(f != nullptr);
}

static Value makeModule(const std::string& name, std::initializer_list<std::pair<const char*, Value>> items) {
    auto m = makeObj<ModuleObj>(name);
    for (auto& p : items) m->natives[intern(p.first)] = p.second;
    return Value::obj(m);
}

static Value mathNamed(const char* n) {
    auto b = makeObj<BuiltinObj>(n, mathFn1);
    b->data = mkStr(n);
    return Value::obj(b);
}

Value Interp::nativeModule(const std::string& name) {
    {
        Value v = stdlibModule(*this, name);   // stdlib.cpp: json, re, datetime, os, ...
        if (!v.isNone()) return v;
    }
    if (name == "copy") return copyModule(*this);
    if (name == "zadania" || name == "tasks" || name == "asyncio") return schedModule(*this);
    if (name == "math") {
        auto m = makeModule("math", {
            {"pi", Value::flt(3.14159265358979323846)}, {"e", Value::flt(2.71828182845904523536)},
            {"tau", Value::flt(6.28318530717958647692)}, {"inf", Value::flt(INFINITY)}, {"nan", Value::flt(NAN)},
            {"log", mkBuiltin("log", mathLog)}, {"pow", mkBuiltin("pow", mathPow)}, {"atan2", mkBuiltin("atan2", mathAtan2)},
            {"hypot", mkBuiltin("hypot", mathHypot)}, {"isqrt", mkBuiltin("isqrt", mathIsqrt)}, {"gcd", mkBuiltin("gcd", mathGcd)},
            {"lcm", mkBuiltin("lcm", mathLcm)}, {"factorial", mkBuiltin("factorial", mathFactorial)},
        });
        for (const char* n : {"sqrt", "sin", "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh", "exp", "log10",
                              "log2", "fabs", "floor", "ceil", "trunc", "isnan", "isinf", "isfinite", "degrees", "radians"})
            as<ModuleObj>(m)->natives[intern(n)] = mathNamed(n);
        return m;
    }
    if (name == "time") {
        return makeModule("time", {{"time", mkBuiltin("time", timeTime)}, {"perf_counter", mkBuiltin("perf_counter", timePerf)},
                                   {"monotonic", mkBuiltin("monotonic", timePerf)}, {"sleep", mkBuiltin("sleep", timeSleep)}});
    }
    if (name == "random") {
        return makeModule("random", {{"random", mkBuiltin("random", rndRandom)}, {"randint", mkBuiltin("randint", rndRandint)},
                                     {"uniform", mkBuiltin("uniform", rndUniform)}, {"choice", mkBuiltin("choice", rndChoice)},
                                     {"shuffle", mkBuiltin("shuffle", rndShuffle)}, {"seed", mkBuiltin("seed", rndSeed)}});
    }
    if (name == "sys") {
        std::vector<Value> av;
        for (auto& s : argv) av.push_back(mkStr(s));
        std::vector<Value> paths;
        for (auto& s : searchPaths) paths.push_back(mkStr(s));
#ifdef _WIN32
        const char* plat = "windows";
#else
        const char* plat = "linux";
#endif
        return makeModule("sys", {{"argv", mkList(av)}, {"version", mkStr("Axiom 0.2.0")}, {"stdout", sysStream(*this, false)},
                                  {"stderr", sysStream(*this, true)}, {"stdin", sysStream(*this, false)},
                                  {"platform", mkStr(plat)}, {"path", mkList(paths)}, {"exit", mkBuiltin("exit", bExit)},
                                  {"executable", mkStr(selfExe)}});
    }
    if (name == "os") {
#ifdef _WIN32
        const char* sep = "\\"; const char* osn = "nt";
#else
        const char* sep = "/"; const char* osn = "posix";
#endif
        return makeModule("os", {{"getenv", mkBuiltin("getenv", osGetenv)}, {"sep", mkStr(sep)}, {"name", mkStr(osn)},
                                 {"exists", mkBuiltin("exists", osExists)}});
    }
    return Value();
}

// ======================================================================= instalacja
void Interp::installBuiltins() {
    builtins = makeObj<Env>();
    builtins->boundary = true;
    auto def = [&](const char* n, Value v) { builtins->define(intern(n), v); };
    auto mkCls = [&](const char* n, ClassFlavor fl, ClassObj* base, NativeFn ctor, bool visible) -> ClassObj* {
        auto c = makeObj<ClassObj>(n);
        c->flavor = fl;
        c->ctor = ctor;
        c->mro.push_back(c.get());
        if (base) {
            c->bases.push_back(base);
            for (ClassObj* m : base->mro) c->mro.push_back(m);
        }
        classes[n] = c.get();
        classRefs.push_back(c);
        if (visible) def(n, Value::obj(c));
        return c.get();
    };
    ClassObj* object = mkCls("object", ClassFlavor::Builtin, nullptr, ctorObject, true);
    object->ctor = ctorObject;
    mkCls("NoneType", ClassFlavor::Builtin, object, ctorNoInstance, false);
    mkCls("int", ClassFlavor::Builtin, object, ctorInt, true);
    mkCls("bool", ClassFlavor::Builtin, object, ctorBool, true);
    mkCls("float", ClassFlavor::Builtin, object, ctorFloat, true);
    mkCls("complex", ClassFlavor::Builtin, object, nullptr, true);
    mkCls("bytes", ClassFlavor::Builtin, object, nullptr, true);
    mkCls("generator", ClassFlavor::Builtin, object, nullptr, false);
    mkCls("Matrix", ClassFlavor::Builtin, object, nullptr, true);
    mkCls("slice", ClassFlavor::Builtin, object, nullptr, false);
    mkCls("str", ClassFlavor::Builtin, object, ctorStr, true);
    mkCls("list", ClassFlavor::Builtin, object, ctorList, true);
    mkCls("tuple", ClassFlavor::Builtin, object, ctorTuple, true);
    mkCls("dict", ClassFlavor::Builtin, object, ctorDict, true);
    mkCls("set", ClassFlavor::Builtin, object, ctorSet, true);
    mkCls("range", ClassFlavor::Builtin, object, ctorRange, true);
    // List<T>, Dict<K, V>, Set<T> — nazwy kolekcji generycznych (List<int>() tworzy listę typowaną)
    for (auto [alias, real] : {std::pair<const char*, const char*>{"List", "list"}, {"Dict", "dict"}, {"Set", "set"}})
        for (auto& r : classRefs) if (static_cast<ClassObj*>(r.get())->name == real) def(alias, Value::obj(r));
    mkCls("type", ClassFlavor::Builtin, object, ctorType, true);
    mkCls("function", ClassFlavor::Builtin, object, ctorNoInstance, false);
    mkCls("module", ClassFlavor::Builtin, object, ctorNoInstance, false);
    mkCls("Query", ClassFlavor::Builtin, object, ctorNoInstance, true);
    mkCls("Task", ClassFlavor::Builtin, object, ctorNoInstance, true);
    mkCls("file", ClassFlavor::Builtin, object, ctorNoInstance, false);
    mkCls("Group", ClassFlavor::Builtin, object, ctorNoInstance, true);
    // aliasy typów liczbowych (do isinstance i adnotacji)
    for (const char* n : {"i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "isize", "usize"}) def(n, Value::obj(classRefs[2]));
    for (const char* n : {"f16", "bf16", "f32", "f64"}) def(n, Value::obj(classRefs[4]));

    // atrybuty (jak w C#): class Tabela(Attribute) { ... }  @Tabela("osoby") class Osoba { ... }
    mkCls("Attribute", ClassFlavor::Class, object, nullptr, true);

    // hierarchia wyjątków
    ClassObj* base = mkCls("BaseException", ClassFlavor::Class, object, nullptr, true);
    base->attrs[intern("__init__")] = mkBuiltin("__init__", excInit);
    ClassObj* exc = mkCls("Exception", ClassFlavor::Class, base, nullptr, true);
    mkCls("KeyboardInterrupt", ClassFlavor::Class, base, nullptr, true);
    mkCls("SystemExit", ClassFlavor::Class, base, nullptr, true);
    ClassObj* arith = mkCls("ArithmeticError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("ZeroDivisionError", ClassFlavor::Class, arith, nullptr, true);
    mkCls("OverflowError", ClassFlavor::Class, arith, nullptr, true);
    ClassObj* lookupE = mkCls("LookupError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("IndexError", ClassFlavor::Class, lookupE, nullptr, true);
    mkCls("KeyError", ClassFlavor::Class, lookupE, nullptr, true);
    ClassObj* valueE = mkCls("ValueError", ClassFlavor::Class, exc, nullptr, true);
    ClassObj* unicodeE = mkCls("UnicodeError", ClassFlavor::Class, valueE, nullptr, true);
    mkCls("UnicodeEncodeError", ClassFlavor::Class, unicodeE, nullptr, true);
    mkCls("UnicodeDecodeError", ClassFlavor::Class, unicodeE, nullptr, true);
    mkCls("MemoryError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("TimeoutError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("CancelledError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("ChannelClosedError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("TypeError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("NameError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("AttributeError", ClassFlavor::Class, exc, nullptr, true);
    ClassObj* runtime = mkCls("RuntimeError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("NotImplementedError", ClassFlavor::Class, runtime, nullptr, true);
    mkCls("RecursionError", ClassFlavor::Class, runtime, nullptr, true);
    mkCls("NeedsError", ClassFlavor::Class, runtime, nullptr, true);     // funkcja bez wymaganej klauzuli needs
    mkCls("AssertionError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("StopIteration", ClassFlavor::Class, exc, nullptr, true);
    mkCls("EOFError", ClassFlavor::Class, exc, nullptr, true);
    ClassObj* oserr = mkCls("OSError", ClassFlavor::Class, exc, nullptr, true);
    def("IOError", Value::obj(classRefs.back()));
    mkCls("FileNotFoundError", ClassFlavor::Class, oserr, nullptr, true);
    mkCls("FileExistsError", ClassFlavor::Class, oserr, nullptr, true);
    mkCls("PermissionError", ClassFlavor::Class, oserr, nullptr, true);
    mkCls("IsADirectoryError", ClassFlavor::Class, oserr, nullptr, true);
    mkCls("NotADirectoryError", ClassFlavor::Class, oserr, nullptr, true);
    ClassObj* imp = mkCls("ImportError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("ModuleNotFoundError", ClassFlavor::Class, imp, nullptr, true);
    mkCls("SyntaxError", ClassFlavor::Class, exc, nullptr, true);
    ClassObj* qerr = mkCls("QueryError", ClassFlavor::Class, exc, nullptr, true);
    mkCls("QueryOrderError", ClassFlavor::Class, qerr, nullptr, true);
    ClassObj* grp = mkCls("ExceptionGroup", ClassFlavor::Class, exc, nullptr, true);
    grp->attrs[intern("__init__")] = mkBuiltin("__init__", excGroupInit);
    (void)oserr;

    struct { const char* n; NativeFn f; } fns[] = {
        {"print", bPrint}, {"input", bInput}, {"len", bLen}, {"next", bNext}, {"abs", bAbs}, {"min", bMin}, {"max", bMax},
        {"sum", bSum}, {"sorted", bSorted}, {"reversed", bReversed}, {"enumerate", bEnumerate}, {"zip", bZip},
        {"map", bMap}, {"filter", bFilter}, {"any", bAny}, {"all", bAll}, {"round", bRound}, {"pow", bPow},
        {"divmod", bDivmod}, {"ord", bOrd}, {"chr", bChr}, {"hex", bHex}, {"oct", bOct}, {"bin", bBin},
        {"repr", bRepr}, {"hash", bHash}, {"id", bId}, {"callable", bCallable}, {"format", bFormat},
        {"isinstance", bIsinstance}, {"issubclass", bIssubclass}, {"getattr", bGetattr}, {"setattr", bSetattr},
        {"hasattr", bHasattr}, {"open", bOpen}, {"exit", bExit}, {"assert", bAssert}, {"gather", bGather},
        {"super", bSuper}, {"iter", bIter},
        // dyrektywy kompilatora
        {"jit", directive}, {"aot", directive}, {"parallel_fn", directive}, {"device", gpuDirective},
        {"inline", directive}, {"export", directive}, {"layout", directive}, {"noinline", directive},
    };
    for (auto& f : fns) def(f.n, mkBuiltin(f.n, f.f));
    installComplex(*this, builtins);
    installBytes(*this, builtins);
    installMatrix(*this, builtins);
    installNumeric(*this, builtins);
    installCompat(*this, builtins);    // iter/next, del, copy, dir, eval, funkcje w stylu MATLAB   // rozkłady, FFT, ODE, optymalizacja, statystyka
    installSched(*this, builtins);   // Mutex, Channel, Atomic, Semaphore, Barrier, Event
    installJit(*this, builtins);   // @jit, @aot, @parallel, @elementwise, jit_status
    // funkcje elementowe jak w MATLAB: sin(x), sqrt(A)... (liczba, complex albo macierz)
    for (const char* n : {"sin", "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh", "exp", "log", "log10", "log2", "sqrt",
                          "floor", "ceil"}) {
        if (std::string(n) == "log") { def(n, mkBuiltin("log", mathLog)); continue; }
        def(n, mathNamed(n));
    }
    // `@parallel` — słowo kluczowe w wyrażeniach, ale jako dekorator jest nazwą (patrz parser)
    def("cpu", mkStr("cpu"));
    auto stub = [&](const char* mod, std::initializer_list<const char*> names, const char* stage) {
        auto m = makeObj<ModuleObj>(mod);
        for (const char* n : names) {
            auto b = makeObj<BuiltinObj>(std::string(mod) + "." + n, notYet);
            b->data = mkStr(std::string(mod) + "." + n + "(): " + stage);
            m->natives[intern(n)] = Value::obj(b);
        }
        def(mod, Value::obj(m));
    };
    stub("gpu", {"global_id", "local_id", "block_id", "sync_threads", "shared"}, "GPU Runtime będzie dostępny w etapie 5");
    stub("cuda", {"launch", "stream", "synchronize", "device_count"}, "GPU Runtime będzie dostępny w etapie 5");
    // @cuda jako dekorator: moduł `cuda` jest wywoływalny
    as<ModuleObj>(builtins->find(intern("cuda"))->v)->natives[intern("__call__")] = mkBuiltin("cuda", gpuDirective);
    stub("tensor", {"zeros", "ones", "empty", "rand", "from_list", "arange"}, "tensory będą dostępne w etapie 5");
}

} // namespace ax
