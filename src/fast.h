// Axiom — szybkie ścieżki interpretera: odczyt zmiennych bez kopiowania, arytmetyka na liczbach, sprawdzanie
// prostych typów i wywołania funkcji o stałej liczbie argumentów. Każda z nich obsługuje tylko najczęstszy
// przypadek i oddaje pozostałe ogólnej implementacji, więc nie zmienia zachowania programu.
#pragma once
#include "interp.h"
#include <climits>

#if defined(_MSC_VER)
#define AX_NOINLINE __declspec(noinline)
#define AX_INLINE __forceinline
#else
#define AX_NOINLINE __attribute__((noinline))
#define AX_INLINE inline __attribute__((always_inline))
#endif

namespace ax {

// ---------------------------------------------------------------- arytmetyka
AX_INLINE bool addOvf(int64_t a, int64_t b, int64_t& r) {
    r = (int64_t)((uint64_t)a + (uint64_t)b);
    return ((a ^ r) & (b ^ r)) < 0;
}
AX_INLINE bool subOvf(int64_t a, int64_t b, int64_t& r) {
    r = (int64_t)((uint64_t)a - (uint64_t)b);
    return ((a ^ b) & (a ^ r)) < 0;
}
AX_INLINE bool fits32(int64_t a) { return a == (int32_t)a; }

// Wynik działania na liczbach int / float; false = przypadek dla Interp::binop (przepełnienie, dzielenie przez 0...).
// `out` nie może być obiektem (zwykle świeża wartość).
AX_INLINE bool arithFast(int op, const Value& a, const Value& b, Value& out) {
    using T = Value::T;
    if (a.t == T::Int && b.t == T::Int) {
        const int64_t x = a.i, y = b.i;
        int64_t r;
        switch (op) {
            case OP_ADD: if (addOvf(x, y, r)) return false; out.setInt(r); return true;
            case OP_SUB: if (subOvf(x, y, r)) return false; out.setInt(r); return true;
            case OP_MUL: if (!fits32(x) || !fits32(y)) return false; out.setInt(x * y); return true;
            case OP_DIV: if (!y) return false; out.setFlt((double)x / (double)y); return true;
            case OP_MOD: if (y <= 0) return false; r = x % y; out.setInt(r < 0 ? r + y : r); return true;
            case OP_FLOORDIV: if (y <= 0) return false; r = x / y; if (x % y < 0) r--; out.setInt(r); return true;
            case OP_LT: out.setBool(x < y); return true;
            case OP_LE: out.setBool(x <= y); return true;
            case OP_GT: out.setBool(x > y); return true;
            case OP_GE: out.setBool(x >= y); return true;
            case OP_EQ: out.setBool(x == y); return true;
            case OP_NE: out.setBool(x != y); return true;
            default: return false;
        }
    }
    if ((a.t == T::Float && (b.t == T::Float || b.t == T::Int)) || (a.t == T::Int && b.t == T::Float)) {
        const double x = a.t == T::Float ? a.f : (double)a.i, y = b.t == T::Float ? b.f : (double)b.i;
        switch (op) {
            case OP_ADD: out.setFlt(x + y); return true;
            case OP_SUB: out.setFlt(x - y); return true;
            case OP_MUL: out.setFlt(x * y); return true;
            case OP_DIV: if (y == 0) return false; out.setFlt(x / y); return true;
            case OP_LT: out.setBool(x < y); return true;
            case OP_LE: out.setBool(!(x > y)); return true;     // jak compare(a, b) <= 0
            case OP_GT: out.setBool(x > y); return true;
            case OP_GE: out.setBool(!(x < y)); return true;
            case OP_EQ: out.setBool(x == y); return true;
            case OP_NE: out.setBool(!(x == y)); return true;
            default: return false;
        }
    }
    return false;
}

// ---------------------------------------------------------------- typy proste
// TC_NAMED: sama nazwa typu użytkownika lub parametr T — wartość typu trzeba znaleźć w zasięgu
enum TypeCode : uint8_t { TC_UNKNOWN = 0, TC_SLOW, TC_INT, TC_F64, TC_BOOL, TC_STR, TC_ANY, TC_NAMED };
TypeCode typeCodeOf(TypeNode* t);

// true = wartość pasuje do typu (po ewentualnej konwersji int -> f64)
AX_INLINE bool coerceFast(Value& v, TypeNode* t) {
    TypeCode c = (TypeCode)t->code;
    if (c == TC_UNKNOWN) c = typeCodeOf(t);
    switch (c) {
        case TC_INT: return v.isInt();
        case TC_F64: if (v.isFloat()) return true; if (v.isInt()) { v = Value::flt((double)v.i); return true; } return false;
        case TC_BOOL: return v.isBool();
        case TC_STR: return isKind(v, Kind::Str);
        case TC_ANY: return true;
        default: return false;
    }
}

// ---------------------------------------------------------------- argumenty wywołań (wektory z puli)
struct ArgsLease {
    Args* a;
    static std::vector<Args*>& pool() { static auto* p = new std::vector<Args*>(); return *p; }
    ArgsLease() {
        auto& p = pool();
        if (p.empty()) a = new Args();
        else { a = p.back(); p.pop_back(); }
    }
    ~ArgsLease() {
        a->pos.clear();
        a->kw.clear();
        if (a->pos.capacity() > 64 || pool().size() >= 256) delete a;
        else pool().push_back(a);
    }
    ArgsLease(const ArgsLease&) = delete;
    ArgsLease& operator=(const ArgsLease&) = delete;
};

// ---------------------------------------------------------------- funkcje i bloki: cechy liczone raz
// Funkcja „prosta”: same parametry pozycyjne, bez generyków, yield, async i FFI.
// Parametry typu klasy (Box<int>: T) trafiają do zasięgu metody przed argumentami; false = nazwa T koliduje z parametrem.
inline bool bindingsOk(const TypeBindings& tb, FuncDecl* d) {
    for (auto& b : tb) for (auto& p : d->params) if (p.name == b.first) return false;
    return true;
}
bool computeSimple(FuncDecl* d);
AX_INLINE bool isSimple(FuncDecl* d) { return d->simple < 0 ? computeSimple(d) : d->simple > 0; }
AX_INLINE bool plainFunction(FunctionObj* f) { return isSimple(f->decl) && f->overloads.empty() && f->typeBindings.empty(); }
// Wywołanie z samymi zwykłymi argumentami (bez nazw, * i **).
bool computePlainArgs(Node* call);
AX_INLINE bool plainArgs(Node* call) { return call->mark == 0 ? computePlainArgs(call) : call->mark == 1; }
bool genSupported(FuncDecl* d);      // gen.cpp
bool computeHasDefer(Node* blk);
AX_INLINE bool hasDefer(Node* blk) { return blk->mark == 0 ? computeHasDefer(blk) : blk->mark == 2; }

// Zasięg bloku jest potrzebny tylko wtedy, gdy blok coś w nim zdefiniuje. SM_CHECK: blok przypisuje do prostych
// nazw — wystarczy sprawdzić, że wszystkie istnieją już w bieżącej funkcji (przypisanie trafi wtedy do nich).
enum ScopeMode : uint8_t { SM_UNKNOWN = 0, SM_NONE, SM_CHECK, SM_ALWAYS };
ScopeMode computeScope(Node* blk);
AX_INLINE Var* findLocal(Node* at, Env* e) {      // zmienna w zasięgach bieżącej funkcji / modułu
    for (;; e = e->parent.get()) {
        if (Var* v = e->find(at->name, at->hint)) return v;
        if (e->boundary || !e->parent) return nullptr;
    }
}
inline bool needsScope(Node* blk, Env* env) {
    ScopeMode m = (ScopeMode)blk->scope;
    if (m == SM_UNKNOWN) m = computeScope(blk);
    if (m != SM_CHECK) return m == SM_ALWAYS;
    if (env->classBody) return true;
    for (Node* s : blk->list) {
        Node* t = s->k == NK::Assign ? s->list[0] : s->k == NK::AugAssign ? s->a : nullptr;
        if (t && t->k == NK::Name && !findLocal(t, env)) return true;
    }
    return false;
}

// Wartość wyrażenia bez kopiowania: zmienna lokalna / globalna, pole przez niejawne this, stała.
// nullptr = trzeba użyć eval. Wskaźnik jest ważny do następnego wykonania kodu programu.
const Value* peekName(Interp& I, Node* e, Env* env);
const Value* peekItem(Interp& I, Node* e, const EnvRef& env);    // lista[i], krotka[i]
const Value* peekField(Interp& I, Node* e, const EnvRef& env);   // obiekt.pole
AX_INLINE const Value* peek(Interp& I, Node* e, const EnvRef& env) {
    if (e->k == NK::Name) {
        Env* x = env.get();
        for (; !x->classBody; x = x->parent.get()) {
            if (Var* v = x->find(e->name, e->hint)) return &v->v;
            if (x->boundary || !x->parent) break;
        }
        return peekName(I, e, x);
    }
    if (e->k == NK::Index) return peekItem(I, e, env);
    if (e->k == NK::Attr) return peekField(I, e, env);
    return static_cast<const Value*>(e->cval);
}

// Zapis istniejącego pola obiektu, gdy dostęp jest dozwolony, a pole nie jest readonly i ma prosty typ. false = Interp::setAttr.
inline bool setFieldFast(Interp& I, InstanceObj* inst, int name, Value& v) {
    ClassObj* c = inst->cls;
    if (!c->setAccess.empty() || (c->flavor != ClassFlavor::Class && c->flavor != ClassFlavor::Struct)) return false;
    Value* f = inst->field(name);
    if (!f) return false;
    if (c->anyAccess) {
        for (ClassObj* k : c->mro) if (!k->setAccess.empty()) return false;
        if (!I.accessOk(c, name, I.currentClass())) return false;
    }
    for (auto& fi : c->fields) {
        if (fi.name != name) continue;
        if (fi.readonly || (fi.type && !coerceFast(v, fi.type))) return false;
        break;
    }
    *f = std::move(v);
    return true;
}

} // namespace ax
