// Axiom — liczby całkowite dowolnej precyzji (int jak w Pythonie).
// Wartości mieszczące się w i64 są zwykłymi Value::integer; większe to BigIntObj (znak + moduł
// w podstawie 10^9, cyfry od najmniej znaczącej). Wynik, który zmieści się w i64, wraca do i64.
#include "interp.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>

namespace ax {

namespace {

const uint32_t BASE = 1000000000u;
using Mag = std::vector<uint32_t>;

void trim(Mag& m) { while (!m.empty() && m.back() == 0) m.pop_back(); }

Mag fromU64(uint64_t v) {
    Mag m;
    while (v) { m.push_back((uint32_t)(v % BASE)); v /= BASE; }
    return m;
}

int cmpMag(const Mag& a, const Mag& b) {
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    for (size_t i = a.size(); i-- > 0;) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
Mag addMag(const Mag& a, const Mag& b) {
    Mag r(std::max(a.size(), b.size()) + 1, 0);
    uint64_t carry = 0;
    for (size_t i = 0; i < r.size(); i++) {
        uint64_t s = carry + (i < a.size() ? a[i] : 0) + (i < b.size() ? b[i] : 0);
        r[i] = (uint32_t)(s % BASE);
        carry = s / BASE;
    }
    trim(r);
    return r;
}
Mag subMag(const Mag& a, const Mag& b) {   // |a| >= |b|
    Mag r(a.size(), 0);
    int64_t borrow = 0;
    for (size_t i = 0; i < a.size(); i++) {
        int64_t s = (int64_t)a[i] - borrow - (i < b.size() ? b[i] : 0);
        borrow = s < 0;
        if (s < 0) s += BASE;
        r[i] = (uint32_t)s;
    }
    trim(r);
    return r;
}
Mag mulMag(const Mag& a, const Mag& b) {
    if (a.empty() || b.empty()) return {};
    std::vector<uint64_t> t(a.size() + b.size() + 1, 0);
    for (size_t i = 0; i < a.size(); i++) {
        uint64_t carry = 0;
        for (size_t j = 0; j < b.size(); j++) {
            uint64_t cur = t[i + j] + (uint64_t)a[i] * b[j] + carry;
            t[i + j] = cur % BASE;
            carry = cur / BASE;
        }
        size_t k = i + b.size();
        while (carry) { uint64_t cur = t[k] + carry; t[k] = cur % BASE; carry = cur / BASE; k++; }
    }
    Mag r(t.size());
    for (size_t i = 0; i < t.size(); i++) r[i] = (uint32_t)t[i];
    trim(r);
    return r;
}
Mag mulSmall(const Mag& a, uint32_t m) {
    Mag r(a.size() + 1, 0);
    uint64_t carry = 0;
    for (size_t i = 0; i < a.size(); i++) { uint64_t c = (uint64_t)a[i] * m + carry; r[i] = (uint32_t)(c % BASE); carry = c / BASE; }
    r[a.size()] = (uint32_t)carry;
    trim(r);
    return r;
}
// dzielenie z resztą: cyfra ilorazu wyszukiwana binarnie
void divMag(const Mag& a, const Mag& b, Mag& q, Mag& r) {
    q.assign(a.size(), 0);
    r.clear();
    for (size_t i = a.size(); i-- > 0;) {
        r.insert(r.begin(), a[i]);
        trim(r);
        uint32_t lo = 0, hi = BASE - 1;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo + 1) / 2;
            if (cmpMag(mulSmall(b, mid), r) <= 0) lo = mid; else hi = mid - 1;
        }
        q[i] = lo;
        if (lo) r = subMag(r, mulSmall(b, lo));
    }
    trim(q);
}

struct Big { bool neg = false; Mag m; };

Big toBig(const Value& v) {
    Big b;
    if (v.isInt() || v.isBool()) {
        int64_t x = v.isInt() ? v.i : v.b;
        b.neg = x < 0;
        uint64_t u = x < 0 ? (uint64_t)(-(x + 1)) + 1 : (uint64_t)x;
        b.m = fromU64(u);
    } else {
        auto* o = as<BigIntObj>(v);
        b.neg = o->neg;
        b.m = o->mag;
    }
    return b;
}

Value fromBig(Big b) {
    trim(b.m);
    if (b.m.empty()) return Value::integer(0);
    if (b.m.size() <= 3) {   // < 10^27: sprawdź, czy mieści się w i64
        uint64_t v = 0;
        bool over = false;
        for (size_t i = b.m.size(); i-- > 0;) {
            if (v > (UINT64_MAX - b.m[i]) / BASE) { over = true; break; }
            v = v * BASE + b.m[i];
        }
        if (!over && !b.neg && v <= (uint64_t)INT64_MAX) return Value::integer((int64_t)v);
        if (!over && b.neg && v <= (uint64_t)INT64_MAX + 1) return Value::integer(v == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)v);
    }
    auto o = std::make_shared<BigIntObj>();
    o->neg = b.neg;
    o->mag = std::move(b.m);
    return Value::obj(o);
}

Big addBig(const Big& a, const Big& b) {
    Big r;
    if (a.neg == b.neg) { r.m = addMag(a.m, b.m); r.neg = a.neg; return r; }
    int c = cmpMag(a.m, b.m);
    if (c == 0) return r;
    if (c > 0) { r.m = subMag(a.m, b.m); r.neg = a.neg; }
    else { r.m = subMag(b.m, a.m); r.neg = b.neg; }
    return r;
}
Big negBig(Big a) { if (!a.m.empty()) a.neg = !a.neg; return a; }
Big mulBig(const Big& a, const Big& b) { Big r; r.m = mulMag(a.m, b.m); r.neg = !r.m.empty() && a.neg != b.neg; return r; }
// dzielenie z zaokrągleniem w dół (jak // i % w Pythonie)
void floorDivMod(const Big& a, const Big& b, Big& q, Big& r) {
    Mag qm, rm;
    divMag(a.m, b.m, qm, rm);
    q.m = qm; q.neg = !qm.empty() && a.neg != b.neg;
    r.m = rm; r.neg = !rm.empty() && a.neg;
    if (!rm.empty() && a.neg != b.neg) {   // korekta do podłogi
        Big one; one.m = {1};
        q = addBig(q, negBig(one));
        r = addBig(r, b);
    }
}

bool isBigOrInt(const Value& v) { return v.isInt() || v.isBool() || isKind(v, Kind::BigInt); }

}   // namespace

std::string bigToString(const Value& v) {
    auto* o = as<BigIntObj>(v);
    std::string s = std::to_string(o->mag.back());
    char buf[16];
    for (size_t i = o->mag.size() - 1; i-- > 0;) { std::snprintf(buf, sizeof buf, "%09u", o->mag[i]); s += buf; }
    return (o->neg ? "-" : "") + s;
}

double bigToDouble(const Value& v) {
    auto* o = as<BigIntObj>(v);
    double d = 0;
    for (size_t i = o->mag.size(); i-- > 0;) d = d * BASE + o->mag[i];
    return o->neg ? -d : d;
}

Value parseBigInt(const std::string& digitsIn, int base) {
    std::string digits;
    bool neg = false;
    for (char c : digitsIn) if (c != '_') digits += c;
    size_t i = 0;
    if (!digits.empty() && (digits[0] == '-' || digits[0] == '+')) { neg = digits[0] == '-'; i = 1; }
    Big b;
    for (; i < digits.size(); i++) {
        char c = (char)std::tolower((unsigned char)digits[i]);
        int d = std::isdigit((unsigned char)c) ? c - '0' : c - 'a' + 10;
        if (d < 0 || d >= base) return Value();
        b.m = mulSmall(b.m, (uint32_t)base);
        b.m = addMag(b.m, fromU64((uint64_t)d));
    }
    b.neg = neg && !b.m.empty();
    return fromBig(b);
}

// Operacja całkowita z promocją do dowolnej precyzji. Zwraca false, gdy operacja nie dotyczy liczb całkowitych.
bool bigBinop(Interp& I, int op, const Value& a, const Value& b, Value& out) {
    if (!isBigOrInt(a) || !isBigOrInt(b)) {
        // BigInt z float: liczymy na double
        if ((isKind(a, Kind::BigInt) && b.isFloat()) || (isKind(b, Kind::BigInt) && a.isFloat())) {
            Value x = isKind(a, Kind::BigInt) ? Value::flt(bigToDouble(a)) : a;
            Value y = isKind(b, Kind::BigInt) ? Value::flt(bigToDouble(b)) : b;
            out = I.binop(op, x, y);
            return true;
        }
        return false;
    }
    Big x = toBig(a), y = toBig(b);
    switch (op) {
        case OP_ADD: out = fromBig(addBig(x, y)); return true;
        case OP_SUB: out = fromBig(addBig(x, negBig(y))); return true;
        case OP_MUL: out = fromBig(mulBig(x, y)); return true;
        case OP_FLOORDIV: case OP_MOD: {
            if (y.m.empty()) I.raise("ZeroDivisionError", op == OP_MOD ? "modulo przez zero" : "dzielenie całkowite przez zero");
            Big q, r;
            floorDivMod(x, y, q, r);
            out = fromBig(op == OP_MOD ? r : q);
            return true;
        }
        case OP_DIV: {
            if (y.m.empty()) I.raise("ZeroDivisionError", "dzielenie przez zero");
            double dx = a.isObj() ? bigToDouble(a) : (double)(a.isInt() ? a.i : a.b);
            double dy = b.isObj() ? bigToDouble(b) : (double)(b.isInt() ? b.i : b.b);
            out = Value::flt(dx / dy);
            return true;
        }
        case OP_POW: {
            if (y.neg) {
                double dx = a.isObj() ? bigToDouble(a) : (double)a.i;
                out = Value::flt(std::pow(dx, b.isObj() ? bigToDouble(b) : (double)b.i));
                return true;
            }
            if (y.m.size() > 1 || (!y.m.empty() && y.m[0] > 10000000)) I.raise("OverflowError", "wykładnik zbyt duży");
            uint64_t e = y.m.empty() ? 0 : y.m[0];
            Big res; res.m = {1};
            Big base = x;
            while (e) { if (e & 1) res = mulBig(res, base); e >>= 1; if (e) base = mulBig(base, base); }
            out = fromBig(res);
            return true;
        }
        case OP_SHL: case OP_SHR: {
            if (!b.isInt()) I.raise("OverflowError", "przesunięcie zbyt duże");
            if (b.i < 0) I.raise("ValueError", "ujemne przesunięcie");
            Big p; p.m = {1};
            Big two; two.m = {2};
            int64_t n = b.i;
            Big pw = p, bb = two;
            while (n) { if (n & 1) pw = mulBig(pw, bb); n >>= 1; if (n) bb = mulBig(bb, bb); }
            if (op == OP_SHL) { out = fromBig(mulBig(x, pw)); return true; }
            Big q, r;
            floorDivMod(x, pw, q, r);
            out = fromBig(q);
            return true;
        }
        case OP_EQ: out = Value::boolean(x.neg == y.neg && cmpMag(x.m, y.m) == 0); return true;
        case OP_NE: out = Value::boolean(!(x.neg == y.neg && cmpMag(x.m, y.m) == 0)); return true;
        case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
            int c;
            if (x.neg != y.neg) c = x.neg ? -1 : 1;
            else c = x.neg ? -cmpMag(x.m, y.m) : cmpMag(x.m, y.m);
            out = Value::boolean(op == OP_LT ? c < 0 : op == OP_LE ? c <= 0 : op == OP_GT ? c > 0 : c >= 0);
            return true;
        }
        default:
            I.raise("TypeError", std::string("operator '") + opName(op) + "' nie jest jeszcze obsługiwany dla dużych liczb całkowitych");
    }
}

Value bigNeg(const Value& a) { return fromBig(negBig(toBig(a))); }
Value bigAbs(const Value& a) { Big b = toBig(a); b.neg = false; return fromBig(b); }
int bigCompare(const Value& a, const Value& b) {
    Big x = toBig(a), y = toBig(b);
    if (x.neg != y.neg) return x.neg ? -1 : 1;
    int c = cmpMag(x.m, y.m);
    return x.neg ? -c : c;
}
size_t bigHash(const Value& v) { return std::hash<std::string>()(bigToString(v)); }

} // namespace ax
