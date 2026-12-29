// Axiom — operacje na wartościach: interning, UTF-8, słowniki, porównania, tekst, formatowanie.
#include "interp.h"
#include <cmath>
#include <cstring>
#include <algorithm>
#include <cinttypes>

namespace ax {

// ======================================================================= pamięć
const Value& charStr(unsigned char c) {
    static const std::vector<Value>* table = [] {
        auto* t = new std::vector<Value>();
        for (int i = 0; i < 128; i++) t->push_back(mkStr(std::string(1, (char)i)));
        return t;
    }();
    return (*table)[c];
}

void* Pool::refill(size_t cls) {
    const size_t sz = cls * 16, n = 16384 / sz;
    char* block = static_cast<char*>(::operator new(sz * n));   // żyje do końca programu
    for (size_t i = 1; i < n; i++) {
        auto* f = reinterpret_cast<Free*>(block + i * sz);
        f->next = lists[cls];
        lists[cls] = f;
    }
    return block;
}

void Env::addIndex() {
    if (!index) {
        index = std::make_unique<std::unordered_map<int, size_t>>();
        for (size_t i = 0; i < vars.size(); i++) (*index)[vars[i].name] = i;
    } else (*index)[vars.back().name] = vars.size() - 1;
}
void envFree(Env* e) {
    e->rc = 1;                   // destruktory wartości nie mogą zwolnić zasięgu drugi raz
    e->clearVars();
    e->parent.reset();
    e->rc = 0;
    if (EnvPool::free.size() >= 65536 || e->vars.capacity() > 64) { delete e; return; }
    e->boundary = false;
    e->fn = nullptr;
    e->classBody = e->ownerClass = nullptr;
    e->file = nullptr;
    e->module = nullptr;
    EnvPool::free.push_back(e);
}

uint32_t g_classVersion = 1;

// ======================================================================= interning
static std::vector<std::string>& nameTable() { static std::vector<std::string> t; return t; }
static std::unordered_map<std::string, int>& nameIndex() { static std::unordered_map<std::string, int> m; return m; }

int intern(const std::string& s) {
    auto& idx = nameIndex();
    auto it = idx.find(s);
    if (it != idx.end()) return it->second;
    int id = (int)nameTable().size();
    nameTable().push_back(s);
    idx.emplace(s, id);
    return id;
}
const std::string& nameOf(int id) {
    static const std::string unknown = "?";
    if (id < 0 || id >= (int)nameTable().size()) return unknown;
    return nameTable()[id];
}

// ======================================================================= UTF-8
void utf8Append(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
    }
}

std::vector<uint32_t> utf8Decode(const std::string& s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        uint32_t cp; int n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c >> 5) == 6) { cp = c & 0x1F; n = 2; }
        else if ((c >> 4) == 14) { cp = c & 0x0F; n = 3; }
        else if ((c >> 3) == 30) { cp = c & 0x07; n = 4; }
        else { out.push_back(0xFFFD); i++; continue; }
        if (i + n > s.size()) { out.push_back(0xFFFD); break; }
        for (int k = 1; k < n; k++) cp = (cp << 6) | (s[i + k] & 0x3F);
        out.push_back(cp);
        i += n;
    }
    return out;
}

std::string utf8Encode(const std::vector<uint32_t>& cps, size_t from, size_t to) {
    std::string s;
    if (to > cps.size()) to = cps.size();
    for (size_t i = from; i < to; i++) utf8Append(s, cps[i]);
    return s;
}

size_t utf8Length(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) if ((c & 0xC0) != 0x80) n++;
    return n;
}

static uint32_t cpUpper(uint32_t c) {
    if (c < 0x80) return (c >= 'a' && c <= 'z') ? c - 32 : c;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;
    if (c == 0xFF) return 0x178;
    if ((c >= 0x100 && c <= 0x12F) || (c >= 0x132 && c <= 0x137) || (c >= 0x14A && c <= 0x177)) return (c & 1) ? c - 1 : c;
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c : c - 1;
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return c - 32;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c;
}
static uint32_t cpLower(uint32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c == 0x178) return 0xFF;
    if ((c >= 0x100 && c <= 0x12F) || (c >= 0x132 && c <= 0x137) || (c >= 0x14A && c <= 0x177)) return (c & 1) ? c : c + 1;
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c + 1 : c;
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return c + 32;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return c;
}
std::string strUpper(const std::string& s) {
    std::string o; for (uint32_t c : utf8Decode(s)) utf8Append(o, cpUpper(c)); return o;
}
std::string strLower(const std::string& s) {
    std::string o; for (uint32_t c : utf8Decode(s)) utf8Append(o, cpLower(c)); return o;
}

// ======================================================================= konstruktory
Value mkStr(std::string s) { return Value::obj(makeObj<StrObj>(std::move(s))); }
Value mkList(std::vector<Value> items) { auto l = makeObj<ListObj>(); l->items = std::move(items); return Value::obj(l); }
Value mkTuple(std::vector<Value> items) { auto t = makeObj<TupleObj>(); t->items = std::move(items); return Value::obj(t); }
Value mkDict() { return Value::obj(makeObj<DictObj>()); }
Value mkBuiltin(const char* name, NativeFn fn) { return Value::obj(makeObj<BuiltinObj>(name, fn)); }

// ======================================================================= słownik
size_t ValueHash::operator()(const Value& v) const { return g_interp->hashValue(v); }
bool ValueEq::operator()(const Value& a, const Value& b) const { return g_interp->equals(a, b); }

size_t DictObj::locate(const Value& k, size_t h) const {
    if (slots.empty()) return SIZE_MAX;
    size_t m = slots.size() - 1;
    for (size_t p = h & m;; p = (p + 1) & m) {
        uint32_t s = slots[p];
        if (s == 0) return SIZE_MAX;
        if (s == 1 || hashes[s - 2] != h) continue;
        const Value& e = entries[s - 2].first;
        if (e.isInt() && k.isInt() ? e.i == k.i : g_interp->equals(e, k)) return p;
    }
}
void DictObj::rehash(size_t cap) {
    slots.assign(cap, 0);
    used = 0;
    size_t m = cap - 1;
    for (size_t j = 0; j < entries.size(); j++) {
        if (!alive[j]) continue;
        size_t p = hashes[j] & m;
        while (slots[p]) p = (p + 1) & m;
        slots[p] = (uint32_t)j + 2;
        used++;
    }
}
Value* DictObj::find(const Value& k) {
    size_t h = g_interp->hashValue(k);   // także dla pustego słownika: klucz niehaszowalny to błąd
    size_t p = locate(k, h);
    return p == SIZE_MAX ? nullptr : &entries[slots[p] - 2].second;
}
void DictObj::set(const Value& k, const Value& v) {
    size_t h = g_interp->hashValue(k);
    size_t p = locate(k, h);
    if (p != SIZE_MAX) { entries[slots[p] - 2].second = v; return; }
    if ((used + 1) * 3 > slots.size() * 2) {
        size_t cap = 8;
        while (cap < (count + 1) * 3) cap *= 2;
        rehash(cap);
    }
    size_t m = slots.size() - 1;
    p = h & m;
    while (slots[p] > 1) p = (p + 1) & m;
    if (slots[p] == 0) used++;
    slots[p] = (uint32_t)entries.size() + 2;
    entries.emplace_back(k, v);
    alive.push_back(true);
    hashes.push_back(h);
    count++;
}
bool DictObj::erase(const Value& k) {
    size_t p = locate(k, g_interp->hashValue(k));
    if (p == SIZE_MAX) return false;
    size_t i = slots[p] - 2;
    slots[p] = 1;
    alive[i] = false;
    std::pair<Value, Value> dead;
    std::swap(dead, entries[i]);         // destruktory wartości dopiero po uporządkowaniu słownika
    count--;
    // kompaktowanie przy dużej liczbie usuniętych
    if (entries.size() > 32 && count < entries.size() / 2) {
        std::vector<std::pair<Value, Value>> ne;
        std::vector<size_t> nh;
        ne.reserve(count);
        nh.reserve(count);
        for (size_t j = 0; j < entries.size(); j++) if (alive[j]) { ne.push_back(std::move(entries[j])); nh.push_back(hashes[j]); }
        entries = std::move(ne);
        hashes = std::move(nh);
        alive.assign(entries.size(), true);
        rehash(slots.size());
    }
    return true;
}

// ======================================================================= klasy
const Value* ClassObj::lookup(int attr) const {
    // bezpośrednio adresowana pamięć podręczna (klasa, nazwa) -> atrybut; ważna do zmiany którejkolwiek klasy
    struct Entry { const ClassObj* cls = nullptr; int attr = -1; uint32_t version = 0; const Value* v = nullptr; };
    static Entry cache[1024];
    Entry& en = cache[(((uintptr_t)this >> 4) ^ (uintptr_t)attr * 31) & 1023];
    if (en.cls == this && en.attr == attr && en.version == g_classVersion) return en.v;
    const Value* v = lookupSlow(attr);
    en = Entry{this, attr, g_classVersion, v};
    return v;
}
const Value* ClassObj::lookupSlow(int attr) const {
    for (ClassObj* c : mro) {
        auto it = c->attrs.find(attr);
        if (it != c->attrs.end()) return &it->second;
    }
    return nullptr;
}
bool ClassObj::isSubclassOf(const ClassObj* other) const {
    for (ClassObj* c : mro) if (c == other) return true;
    return false;
}

// ======================================================================= prawdziwość, równość, porządek
bool Interp::truthy(const Value& v) {
    switch (v.t) {
        case Value::T::None: return false;
        case Value::T::Bool: return v.b;
        case Value::T::Int: return v.i != 0;
        case Value::T::Float: return v.f != 0.0;
        default: break;
    }
    switch (v.o->kind) {
        case Kind::Str: return !as<StrObj>(v)->s.empty();
        case Kind::List: return !as<ListObj>(v)->items.empty();
        case Kind::Tuple: return !as<TupleObj>(v)->items.empty();
        case Kind::Dict: return as<DictObj>(v)->count > 0;
        case Kind::Set: return as<SetObj>(v)->d.count > 0;
        case Kind::Range: return as<RangeObj>(v)->length() > 0;
        case Kind::Complex: return as<ComplexObj>(v)->re != 0 || as<ComplexObj>(v)->im != 0;
        case Kind::Bytes: return !as<BytesObj>(v)->data.empty();
        case Kind::BigInt: return true;
        case Kind::Matrix: return matrixTruthy(v);
        case Kind::Group: return !as<GroupObj>(v)->items.empty();
        case Kind::Instance: {
            static int bl = intern("__bool__"), ln = intern("__len__");
            auto* inst = as<InstanceObj>(v);
            if (const Value* m = findInstanceMethod(inst, bl)) { Args a; return truthy(callMethod(v, bl, a)); (void)m; }
            if (findInstanceMethod(inst, ln)) { Args a; return truthy(callMethod(v, ln, a)); }
            if (Value* b = backing(v)) return truthy(*b);
            return true;
        }
        default: return true;
    }
}

bool Interp::identical(const Value& a, const Value& b) {
    if (a.t != b.t) return false;
    switch (a.t) {
        case Value::T::None: return true;
        case Value::T::Bool: return a.b == b.b;
        case Value::T::Int: return a.i == b.i;
        case Value::T::Float: return a.f == b.f;
        default: return a.o == b.o;
    }
}

bool Interp::equals(const Value& a, const Value& b) {
    if (isKind(a, Kind::BigInt) || isKind(b, Kind::BigInt)) {
        Value r;
        if (bigBinop(*this, OP_EQ, a, b, r)) return r.b;
        return false;
    }
    if (isComplex(a) || isComplex(b)) {
        Value r;
        if (complexBinop(*this, OP_EQ, a, b, r)) return r.b;
        return false;
    }
    if (a.isNum() && b.isNum()) {
        if (a.isFloat() || b.isFloat()) return a.num() == b.num();
        int64_t x = a.isInt() ? a.i : a.b, y = b.isInt() ? b.i : b.b;
        return x == y;
    }
    if (a.isNone() || b.isNone()) return a.isNone() && b.isNone();
    if (!a.isObj() || !b.isObj()) {
        if (a.isObj() && a.o->kind == Kind::Instance) goto inst;
        if (b.isObj() && b.o->kind == Kind::Instance) goto inst;
        return false;
    }
    if (a.o == b.o) return true;
    if (a.o->kind == Kind::Instance || b.o->kind == Kind::Instance) goto inst;
    if (a.o->kind != b.o->kind) return false;
    switch (a.o->kind) {
        case Kind::Str: return as<StrObj>(a)->s == as<StrObj>(b)->s;
        case Kind::Bytes: return as<BytesObj>(a)->data == as<BytesObj>(b)->data;
        case Kind::Matrix: return matrixEquals(a, b);
        case Kind::List: case Kind::Tuple: {
            auto& x = a.o->kind == Kind::List ? as<ListObj>(a)->items : as<TupleObj>(a)->items;
            auto& y = b.o->kind == Kind::List ? as<ListObj>(b)->items : as<TupleObj>(b)->items;
            if (x.size() != y.size()) return false;
            for (size_t i = 0; i < x.size(); i++) if (!equals(x[i], y[i])) return false;
            return true;
        }
        case Kind::Dict: {
            auto* x = as<DictObj>(a); auto* y = as<DictObj>(b);
            if (x->count != y->count) return false;
            bool ok = true;
            x->each([&](const Value& k, const Value& v) {
                if (!ok) return;
                Value* o = y->find(k);
                if (!o || !equals(v, *o)) ok = false;
            });
            return ok;
        }
        case Kind::Set: {
            auto* x = as<SetObj>(a); auto* y = as<SetObj>(b);
            if (x->d.count != y->d.count) return false;
            bool ok = true;
            x->d.each([&](const Value& k, const Value&) { if (ok && !y->d.find(k)) ok = false; });
            return ok;
        }
        case Kind::Range: {
            auto* x = as<RangeObj>(a); auto* y = as<RangeObj>(b);
            return x->start == y->start && x->stop == y->stop && x->step == y->step;
        }
        case Kind::Group: return equals(as<GroupObj>(a)->key, as<GroupObj>(b)->key) &&
                                 equals(mkList(as<GroupObj>(a)->items), mkList(as<GroupObj>(b)->items));
        default: return false;
    }
inst:
    {
        static int eq = intern("__eq__");
        if (isKind(a, Kind::Instance) && findInstanceMethod(as<InstanceObj>(a), eq)) {
            Args ar; ar.pos.push_back(b);
            return truthy(callMethod(a, eq, ar));
        }
        if (isKind(b, Kind::Instance) && findInstanceMethod(as<InstanceObj>(b), eq)) {
            Args ar; ar.pos.push_back(a);
            return truthy(callMethod(b, eq, ar));
        }
        if (backing(a) || backing(b)) return equals(backing(a) ? *backing(a) : a, backing(b) ? *backing(b) : b);
        // warianty enum z danymi: porównanie strukturalne
        if (isKind(a, Kind::Instance) && isKind(b, Kind::Instance)) {
            auto* x = as<InstanceObj>(a); auto* y = as<InstanceObj>(b);
            if (x->cls == y->cls && (x->cls->flavor == ClassFlavor::Variant || x->cls->flavor == ClassFlavor::Struct)) {
                if (x->fields.size() != y->fields.size()) return false;
                for (auto& f : x->fields) {
                    Value* o = y->field(f.first);
                    if (!o || !equals(f.second, *o)) return false;
                }
                return true;
            }
        }
        return a.isObj() && b.isObj() && a.o == b.o;
    }
}

int Interp::compare(const Value& a, const Value& b) {
    if (a.isInt() && b.isInt()) return a.i < b.i ? -1 : a.i > b.i;
    if ((isKind(a, Kind::BigInt) || isKind(b, Kind::BigInt))) {
        if ((a.isInt() || isKind(a, Kind::BigInt)) && (b.isInt() || isKind(b, Kind::BigInt))) return bigCompare(a, b);
        if ((a.isNum() || isKind(a, Kind::BigInt)) && (b.isNum() || isKind(b, Kind::BigInt))) {
            double x = isKind(a, Kind::BigInt) ? bigToDouble(a) : a.num(), y = isKind(b, Kind::BigInt) ? bigToDouble(b) : b.num();
            return x < y ? -1 : x > y ? 1 : 0;
        }
    }
    if (a.isNum() && b.isNum()) {
        if (a.isFloat() || b.isFloat()) {
            double x = a.num(), y = b.num();
            return x < y ? -1 : x > y ? 1 : 0;
        }
        int64_t x = a.isInt() ? a.i : a.b, y = b.isInt() ? b.i : b.b;
        return x < y ? -1 : x > y ? 1 : 0;
    }
    if (a.isObj() && b.isObj()) {
        Kind ka = a.o->kind, kb = b.o->kind;
        if (ka == Kind::Str && kb == Kind::Str) {
            int c = as<StrObj>(a)->s.compare(as<StrObj>(b)->s);
            return c < 0 ? -1 : c > 0 ? 1 : 0;
        }
        if (ka == Kind::Bytes && kb == Kind::Bytes) {
            int c = as<BytesObj>(a)->data.compare(as<BytesObj>(b)->data);
            return c < 0 ? -1 : c > 0 ? 1 : 0;
        }
        if ((ka == Kind::List || ka == Kind::Tuple) && ka == kb) {
            auto& x = ka == Kind::List ? as<ListObj>(a)->items : as<TupleObj>(a)->items;
            auto& y = kb == Kind::List ? as<ListObj>(b)->items : as<TupleObj>(b)->items;
            size_t n = std::min(x.size(), y.size());
            for (size_t i = 0; i < n; i++) {
                int c = compare(x[i], y[i]);
                if (c) return c;
            }
            return x.size() < y.size() ? -1 : x.size() > y.size() ? 1 : 0;
        }
        if (ka == Kind::Instance || kb == Kind::Instance) {
            // wartości enum porównujemy po wartości
            if (ka == Kind::Instance && kb == Kind::Instance) {
                auto* x = as<InstanceObj>(a); auto* y = as<InstanceObj>(b);
                static int val = intern("value");
                if (x->cls == y->cls && x->cls->flavor == ClassFlavor::Enum) return compare(*x->field(val), *y->field(val));
            }
        }
    }
    // obiekty z __lt__ / __gt__ (także w parze z liczbą lub tekstem: Decimal("1.5") < 2, 2 > Fraction(1, 2))
    bool ia = a.isObj() && a.o->kind == Kind::Instance, ib = b.isObj() && b.o->kind == Kind::Instance;
    if (ia || ib) {
        static int lt = intern("__lt__"), gt = intern("__gt__");
        auto ask = [&](const Value& self, int m, const Value& other, bool& has) {
            has = self.isObj() && self.o->kind == Kind::Instance && findInstanceMethod(as<InstanceObj>(self), m);
            if (!has) return false;
            Args x; x.pos.push_back(other);
            return truthy(callMethod(self, m, x));
        };
        bool h1, h2;
        bool less = ask(a, lt, b, h1);
        if (!h1) less = ask(b, gt, a, h1);
        if (h1) {
            if (less) return -1;
            bool greater = ask(a, gt, b, h2);
            if (!h2) greater = ask(b, lt, a, h2);
            if (h2) return greater ? 1 : 0;
            return equals(a, b) ? 0 : 1;
        }
    }
    raise("TypeError", "nie można porównać '" + typeName(a) + "' i '" + typeName(b) + "'");
}

bool Interp::contains(const Value& c, const Value& item) {
    if (!c.isObj()) raise("TypeError", "typ '" + typeName(c) + "' nie obsługuje operatora 'in'");
    switch (c.o->kind) {
        case Kind::Bytes: {
            const std::string& d = as<BytesObj>(c)->data;
            if (item.isInt()) return item.i >= 0 && item.i < 256 && d.find((char)item.i) != std::string::npos;
            if (isKind(item, Kind::Bytes)) return d.find(as<BytesObj>(item)->data) != std::string::npos;
            raise("TypeError", "'in <bytes>' wymaga liczby 0..255 lub bytes po lewej stronie");
        }
        case Kind::Str: {
            if (!isKind(item, Kind::Str)) raise("TypeError", "'in <str>' wymaga tekstu po lewej stronie");
            return as<StrObj>(c)->s.find(as<StrObj>(item)->s) != std::string::npos;
        }
        case Kind::List: for (auto& x : as<ListObj>(c)->items) if (equals(x, item)) return true; return false;
        case Kind::Tuple: for (auto& x : as<TupleObj>(c)->items) if (equals(x, item)) return true; return false;
        case Kind::Dict: return as<DictObj>(c)->find(item) != nullptr;
        case Kind::Set: return as<SetObj>(c)->d.find(item) != nullptr;
        case Kind::Range: {
            if (!item.isInt()) return item.isFloat() && item.f == std::floor(item.f) && contains(c, Value::integer((int64_t)item.f));
            auto* r = as<RangeObj>(c);
            int64_t x = item.i;
            if (r->step > 0 ? (x < r->start || x >= r->stop) : (x > r->start || x <= r->stop)) return false;
            return (x - r->start) % r->step == 0;
        }
        case Kind::Instance: {
            static int ct = intern("__contains__");
            if (findInstanceMethod(as<InstanceObj>(c), ct)) { Args a; a.pos.push_back(item); return truthy(callMethod(c, ct, a)); }
            if (Value* b = backing(c)) return contains(*b, item);
            break;
        }
        default: break;
    }
    bool found = false;
    iterate(c, [&](const Value& x) { if (equals(x, item)) { found = true; return false; } return true; });
    return found;
}

static inline size_t hashInt(int64_t v) { uint64_t h = (uint64_t)v * 0x9E3779B97F4A7C15ull; return (size_t)(h ^ (h >> 32)); }
size_t Interp::hashValue(const Value& v) {
    switch (v.t) {
        case Value::T::None: return 0x9e3779b9;
        case Value::T::Bool: return hashInt(v.b);
        case Value::T::Int: return hashInt(v.i);
        case Value::T::Float:
            if (v.f == std::floor(v.f) && std::fabs(v.f) < 9.2e18) return hashInt((int64_t)v.f);
            return std::hash<double>()(v.f);
        default: break;
    }
    switch (v.o->kind) {
        case Kind::Str: {
            auto* s = as<StrObj>(v);
            if (!s->hash) s->hash = std::hash<std::string>()(s->s) | 1;
            return s->hash;
        }
        case Kind::BigInt: return bigHash(v);
        case Kind::Bytes: return std::hash<std::string>()(as<BytesObj>(v)->data) ^ 0x5bd1e995;
        case Kind::Complex: {
            auto* c = as<ComplexObj>(v);
            if (c->im == 0) return hashValue(Value::flt(c->re));
            return hashValue(Value::flt(c->re)) * 1000003 ^ std::hash<double>()(c->im);
        }
        case Kind::Tuple: {
            size_t h = 0x345678;
            for (auto& x : as<TupleObj>(v)->items) h = h * 1000003 ^ hashValue(x);
            return h;
        }
        case Kind::List: case Kind::Dict: case Kind::Set: case Kind::Matrix:
            raise("TypeError", "typ '" + typeName(v) + "' nie jest haszowalny (użyj krotki)");
        case Kind::Range: { auto* r = as<RangeObj>(v); return std::hash<int64_t>()(r->start * 31 + r->stop * 17 + r->step); }
        case Kind::Instance: {
            static int hs = intern("__hash__");
            auto* inst = as<InstanceObj>(v);
            if (findInstanceMethod(inst, hs)) { Args a; Value r = callMethod(v, hs, a); return hashValue(r); }
            if (inst->cls->flavor == ClassFlavor::Variant || inst->cls->flavor == ClassFlavor::Struct) {
                size_t h = std::hash<void*>()(inst->cls);
                for (auto& f : inst->fields) h = h * 1000003 ^ hashValue(f.second);
                return h;
            }
            return std::hash<void*>()(v.o.get());
        }
        default: return std::hash<void*>()(v.o.get());
    }
}

// ======================================================================= tekst
std::string fmtFloat(double d) {
    if (std::isnan(d)) return "nan";
    if (std::isinf(d)) return d > 0 ? "inf" : "-inf";
    if (d == 0) return std::signbit(d) ? "-0.0" : "0.0";
    // najkrótsza reprezentacja, która po odczycie daje tę samą liczbę (jak repr() w Pythonie)
    char buf[64];
    int prec = 0;
    for (; prec <= 17; prec++) {
        std::snprintf(buf, sizeof buf, "%.*e", prec, d);
        if (std::strtod(buf, nullptr) == d) break;
    }
    std::string m = buf;
    bool neg = m[0] == '-';
    if (neg) m.erase(0, 1);
    size_t epos = m.find('e');
    int exp = std::atoi(m.c_str() + epos + 1);
    std::string digits;
    for (size_t i = 0; i < epos; i++) if (std::isdigit((unsigned char)m[i])) digits += m[i];
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    std::string out;
    if (exp >= -4 && exp < 16) {
        if (exp >= 0) {
            std::string ip = digits.substr(0, std::min<size_t>(digits.size(), exp + 1));
            while ((int)ip.size() < exp + 1) ip += '0';
            std::string fp = digits.size() > (size_t)exp + 1 ? digits.substr(exp + 1) : "0";
            out = ip + "." + fp;
        } else {
            out = "0." + std::string(-exp - 1, '0') + digits;
        }
    } else {
        out = digits.substr(0, 1);
        if (digits.size() > 1) out += "." + digits.substr(1);
        char e[16];
        std::snprintf(e, sizeof e, "e%c%02d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        out += e;
    }
    return neg ? "-" + out : out;
}

static std::string reprStr(const std::string& s) {
    bool hasSingle = s.find('\'') != std::string::npos, hasDouble = s.find('"') != std::string::npos;
    char q = hasSingle && !hasDouble ? '"' : '\'';
    std::string o(1, q);
    for (unsigned char c : s) {
        switch (c) {
            case '\n': o += "\\n"; break;
            case '\t': o += "\\t"; break;
            case '\r': o += "\\r"; break;
            case '\\': o += "\\\\"; break;
            default:
                if (c == (unsigned char)q) { o += '\\'; o += (char)c; }
                else if (c < 0x20 || c == 0x7F) { char b[8]; std::snprintf(b, sizeof b, "\\x%02x", c); o += b; }
                else o += (char)c;
        }
    }
    o += q;
    return o;
}

std::string Interp::typeName(const Value& v) {
    // kolekcje typowane: List<int>, Dict<str, int>, Set<str>
    if (isKind(v, Kind::List) && as<ListObj>(v)->elem) return "List<" + as<ListObj>(v)->elem->canon + ">";
    if (isKind(v, Kind::Set) && as<SetObj>(v)->elem) return "Set<" + as<SetObj>(v)->elem->canon + ">";
    if (isKind(v, Kind::Dict) && as<DictObj>(v)->keyT)
        return "Dict<" + as<DictObj>(v)->keyT->canon + ", " + as<DictObj>(v)->valT->canon + ">";
    ClassObj* c = typeOf(v);
    return c ? c->name : "?";
}

std::string Interp::str(const Value& v) {
    if (isKind(v, Kind::Str)) return as<StrObj>(v)->s;
    if (isKind(v, Kind::Instance)) {
        static int s = intern("__str__");
        auto* inst = as<InstanceObj>(v);
        if (findInstanceMethod(inst, s)) {
            Args a;
            Value r = callMethod(v, s, a);
            if (!isKind(r, Kind::Str)) raise("TypeError", "__str__ musi zwracać str");
            return as<StrObj>(r)->s;
        }
        if (inst->cls->isSubclassOf(cls("BaseException"))) {
            static int msg = intern("message");
            Value* m = inst->field(msg);
            return m ? str(*m) : "";
        }
        if (Value* b = backing(v)) return str(*b);
    }
    return repr(v);
}

std::string Interp::repr(const Value& v) {
    switch (v.t) {
        case Value::T::None: return "none";
        case Value::T::Bool: return v.b ? "true" : "false";
        case Value::T::Int: return std::to_string(v.i);
        case Value::T::Float: return fmtFloat(v.f);
        default: break;
    }
    switch (v.o->kind) {
        case Kind::Complex: return complexRepr(as<ComplexObj>(v)->re, as<ComplexObj>(v)->im);
        case Kind::BigInt: return bigToString(v);
        case Kind::Generator: return "<generator " + as<GeneratorObj>(v)->name + ">";
        case Kind::Bytes: return bytesRepr(as<BytesObj>(v)->data);
        case Kind::Matrix: return matrixRepr(*this, v);
        case Kind::Slice: return "slice(" + repr(as<SliceObj>(v)->lo) + ", " + repr(as<SliceObj>(v)->hi) + ", " + repr(as<SliceObj>(v)->step) + ")";
        case Kind::Str: return reprStr(as<StrObj>(v)->s);
        case Kind::List: {
            std::string s = "[";
            auto& it = as<ListObj>(v)->items;
            for (size_t i = 0; i < it.size(); i++) { if (i) s += ", "; s += it[i].isObj() && it[i].o == v.o ? "[...]" : repr(it[i]); }
            return s + "]";
        }
        case Kind::Tuple: {
            auto* t = as<TupleObj>(v);
            std::string s = "(";
            for (size_t i = 0; i < t->items.size(); i++) {
                if (i) s += ", ";
                if (i < t->names.size() && t->names[i] >= 0) s += nameOf(t->names[i]) + "=";
                s += repr(t->items[i]);
            }
            if (t->items.size() == 1 && t->names.empty()) s += ",";
            return s + ")";
        }
        case Kind::Dict: {
            auto* d = as<DictObj>(v);
            if (!d->count) return "{:}";
            std::string s = "{";
            bool first = true;
            d->each([&](const Value& k, const Value& x) {
                if (!first) s += ", ";
                first = false;
                s += repr(k) + ": " + repr(x);
            });
            return s + "}";
        }
        case Kind::Set: {
            auto* d = &as<SetObj>(v)->d;
            std::string s = "set{";
            bool first = true;
            d->each([&](const Value& k, const Value&) { if (!first) s += ", "; first = false; s += repr(k); });
            return s + "}";
        }
        case Kind::Range: {
            auto* r = as<RangeObj>(v);
            std::string s = "range(" + std::to_string(r->start) + ", " + std::to_string(r->stop);
            if (r->step != 1) s += ", " + std::to_string(r->step);
            return s + ")";
        }
        case Kind::Function: return "<function " + as<FunctionObj>(v)->decl->name + ">";
        case Kind::Builtin: return "<builtin " + as<BuiltinObj>(v)->name + ">";
        case Kind::BoundMethod: {
            auto* b = as<BoundMethodObj>(v);
            std::string n = isKind(b->fn, Kind::Function) ? as<FunctionObj>(b->fn)->decl->name
                          : isKind(b->fn, Kind::Builtin) ? as<BuiltinObj>(b->fn)->name : "?";
            return "<method " + typeName(b->self) + "." + n + ">";
        }
        case Kind::Class: {
            auto* c = as<ClassObj>(v);
            if (c->flavor == ClassFlavor::Variant && c->enumOwner) return "<variant " + c->enumOwner->name + "." + c->name + ">";
            return "<class '" + c->name + "'>";
        }
        case Kind::Module: return "<module '" + as<ModuleObj>(v)->name + "'>";
        case Kind::Query: case Kind::Thunk: {
            std::vector<Value> items = toVector(v);
            std::string s = "query[";
            for (size_t i = 0; i < items.size(); i++) { if (i) s += ", "; s += repr(items[i]); }
            return s + "]";
        }
        case Kind::Group: {
            auto* g = as<GroupObj>(v);
            return "Group(key=" + repr(g->key) + ", items=" + repr(mkList(g->items)) + ")";
        }
        case Kind::Task: {
            auto* t = as<TaskObj>(v);
            if (!t->done) return "<task " + t->name + tr(": w toku>");
            return t->failed ? "<task: błąd>" : "<task: " + repr(t->result) + ">";
        }
        case Kind::File: return "<file '" + as<FileObj>(v)->path + "'>";
        case Kind::TypeAlias: return "<type " + as<TypeAliasObj>(v)->name + ">";
        case Kind::Instance: {
            auto* inst = as<InstanceObj>(v);
            static int rp = intern("__repr__"), nm = intern("name"), msg = intern("message");
            if (findInstanceMethod(inst, rp)) {
                Args a;
                Value r = callMethod(v, rp, a);
                return isKind(r, Kind::Str) ? as<StrObj>(r)->s : repr(r);
            }
            ClassObj* c = inst->cls;
            if (Value* b = backing(v)) return repr(*b);
            if (c->flavor == ClassFlavor::Enum) return c->name + "." + str(*inst->field(nm));
            if (c->flavor == ClassFlavor::Variant) {
                std::string s = (c->enumOwner ? c->enumOwner->name + "." : "") + c->name + "(";
                for (size_t i = 0; i < inst->fields.size(); i++) { if (i) s += ", "; s += repr(inst->fields[i].second); }
                return s + ")";
            }
            if (c->isSubclassOf(cls("BaseException"))) {
                Value* m = inst->field(msg);
                return c->name + "(" + (m ? repr(*m) : "") + ")";
            }
            if (c->flavor == ClassFlavor::Struct) {
                std::string s = c->name + "(";
                bool first = true;
                for (auto& f : inst->fields) {
                    if (!first) s += ", ";
                    first = false;
                    s += nameOf(f.first) + "=" + repr(f.second);
                }
                return s + ")";
            }
            return "<" + c->name + " object>";
        }
        default: return "<?>";
    }
}

// ----------------------------------------------------------------------- format spec
// [[fill]align][sign][#][0][width][,|_][.precision][type]
std::string Interp::format(const Value& v, const std::string& spec) {
    if (spec.empty()) return str(v);
    if (isKind(v, Kind::Instance)) {
        static int fm = intern("__format__");
        if (findInstanceMethod(as<InstanceObj>(v), fm)) {
            Args a; a.pos.push_back(mkStr(spec));
            return str(callMethod(v, fm, a));
        }
    }
    size_t i = 0;
    std::string fill = " ";
    char align = 0, sign = '-';
    bool alt = false, zero = false;
    int width = -1, prec = -1;
    char group = 0, type = 0;
    auto isAlign = [](char c) { return c == '<' || c == '>' || c == '^' || c == '='; };
    // wypełnienie może być znakiem wielobajtowym
    {
        std::vector<uint32_t> cps = utf8Decode(spec);
        if (cps.size() >= 2 && cps[1] < 128 && isAlign((char)cps[1])) {
            fill.clear(); utf8Append(fill, cps[0]);
            align = (char)cps[1];
            i = utf8Encode(cps, 0, 2).size();
        } else if (!spec.empty() && isAlign(spec[0])) { align = spec[0]; i = 1; }
    }
    if (i < spec.size() && (spec[i] == '+' || spec[i] == '-' || spec[i] == ' ')) sign = spec[i++];
    if (i < spec.size() && spec[i] == '#') { alt = true; i++; }
    if (i < spec.size() && spec[i] == '0') { zero = true; i++; }
    if (i < spec.size() && std::isdigit((unsigned char)spec[i])) {
        width = 0;
        while (i < spec.size() && std::isdigit((unsigned char)spec[i])) width = width * 10 + (spec[i++] - '0');
    }
    if (i < spec.size() && (spec[i] == ',' || spec[i] == '_')) group = spec[i++];
    if (i < spec.size() && spec[i] == '.') {
        i++; prec = 0;
        while (i < spec.size() && std::isdigit((unsigned char)spec[i])) prec = prec * 10 + (spec[i++] - '0');
    }
    if (i < spec.size()) type = spec[i++];
    if (i != spec.size()) raise("ValueError", "niepoprawna specyfikacja formatu '" + spec + "'");

    std::string body;
    bool numeric = v.isNum() && !v.isBool();
    bool neg = false;
    if (numeric || (v.isBool() && type && type != 's')) {
        double d = v.num();
        bool asInt = (v.isInt() || v.isBool()) && (type == 0 || type == 'd' || type == 'x' || type == 'X' ||
                                                   type == 'o' || type == 'b' || type == 'n' || type == 'c');
        if (asInt) {
            int64_t x = v.isInt() ? v.i : v.b;
            neg = x < 0;
            uint64_t ux = neg ? (uint64_t)(-(x + 1)) + 1 : (uint64_t)x;
            if (type == 'c') { utf8Append(body, (uint32_t)x); }
            else {
                int base = type == 'x' || type == 'X' ? 16 : type == 'o' ? 8 : type == 'b' ? 2 : 10;
                const char* digs = type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
                if (ux == 0) body = "0";
                while (ux) { body.insert(body.begin(), digs[ux % base]); ux /= base; }
                if (group && base == 10) {
                    std::string g;
                    int cnt = 0;
                    for (int k = (int)body.size() - 1; k >= 0; k--) {
                        g.insert(g.begin(), body[k]);
                        if (++cnt % 3 == 0 && k > 0) g.insert(g.begin(), group);
                    }
                    body = g;
                }
                if (alt && base != 10) body = std::string("0") + (type == 'x' ? 'x' : type == 'X' ? 'X' : type == 'o' ? 'o' : 'b') + body;
            }
        } else {
            if (type == 'd' || type == 'x' || type == 'X' || type == 'o' || type == 'b')
                raise("ValueError", std::string("kod formatu '") + type + "' wymaga liczby całkowitej");
            neg = std::signbit(d) && !std::isnan(d);
            double ad = std::fabs(d);
            char buf[512];
            char t = type ? type : (prec >= 0 ? 'g' : 0);
            if (t == '%') { std::snprintf(buf, sizeof buf, "%.*f", prec < 0 ? 6 : prec, ad * 100); body = std::string(buf) + "%"; }
            else if (t == 'f' || t == 'F') { std::snprintf(buf, sizeof buf, "%.*f", prec < 0 ? 6 : prec, ad); body = buf; }
            else if (t == 'e' || t == 'E') { std::snprintf(buf, sizeof buf, t == 'e' ? "%.*e" : "%.*E", prec < 0 ? 6 : prec, ad); body = buf; }
            else if (t == 'g' || t == 'G' || t == 'n') { std::snprintf(buf, sizeof buf, t == 'G' ? "%.*G" : "%.*g", prec < 0 ? 6 : (prec == 0 ? 1 : prec), ad); body = buf; }
            else body = fmtFloat(ad);
            if (std::isinf(ad)) body = "inf";
            if (std::isnan(d)) body = "nan";
            if (group) {
                size_t dot = body.find_first_of(".eE%");
                std::string ip = body.substr(0, dot == std::string::npos ? body.size() : dot);
                std::string rest = dot == std::string::npos ? "" : body.substr(dot);
                std::string g;
                int cnt = 0;
                for (int k = (int)ip.size() - 1; k >= 0; k--) {
                    g.insert(g.begin(), ip[k]);
                    if (++cnt % 3 == 0 && k > 0 && std::isdigit((unsigned char)ip[k - 1])) g.insert(g.begin(), group);
                }
                body = g + rest;
            }
        }
        std::string signStr = neg ? "-" : sign == '+' ? "+" : sign == ' ' ? " " : "";
        if (zero && !align) { align = '='; fill = "0"; }
        if (!align) align = '>';
        size_t len = utf8Length(body) + signStr.size();
        if (width > 0 && (int)len < width) {
            size_t pad = width - len;
            std::string pads;
            for (size_t k = 0; k < pad; k++) pads += fill;
            if (align == '=') return signStr + pads + body;
            if (align == '<') return signStr + body + pads;
            if (align == '^') {
                std::string l, r;
                for (size_t k = 0; k < pad / 2; k++) l += fill;
                for (size_t k = 0; k < pad - pad / 2; k++) r += fill;
                return l + signStr + body + r;
            }
            return pads + signStr + body;
        }
        return signStr + body;
    }
    if (type && type != 's') raise("ValueError", std::string("kod formatu '") + type + "' nie pasuje do typu " + typeName(v));
    body = str(v);
    if (prec >= 0) {
        std::vector<uint32_t> cps = utf8Decode(body);
        if ((int)cps.size() > prec) body = utf8Encode(cps, 0, prec);
    }
    if (!align) align = '<';
    size_t len = utf8Length(body);
    if (width > 0 && (int)len < width) {
        size_t pad = width - len;
        std::string l, r;
        if (align == '<') { for (size_t k = 0; k < pad; k++) r += fill; }
        else if (align == '>') { for (size_t k = 0; k < pad; k++) l += fill; }
        else { for (size_t k = 0; k < pad / 2; k++) l += fill; for (size_t k = 0; k < pad - pad / 2; k++) r += fill; }
        return l + body + r;
    }
    return body;
}

} // namespace ax
