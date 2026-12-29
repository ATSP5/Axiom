// Axiom — maszyna rejestrowa: tłumaczenie funkcji na instrukcje i ich wykonywanie (patrz vm.h).
//
// Zasięgi Axiom są blokowe, a w funkcji bez domknięć da się je ustalić przed wykonaniem: przypisanie tworzy zmienną
// w bieżącym bloku, jeśli wcześniej (leksykalnie) nie ma jej w bloku otaczającym. Każda zmienna dostaje więc stały
// rejestr. Wyjątkiem są metody, w których `x = ...` może trafić do pola this: taka zmienna ma rejestr „niepewny”
// (T::Err = jeszcze nie istnieje), sprawdzany przy każdym odczycie.
#include "vm.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <memory>
#include <cstdlib>

namespace ax {

bool g_vmEnabled = [] { const char* e = std::getenv("AXIOM_VM"); return !(e && e[0] == '0'); }();

namespace {

enum Op : uint16_t {
    I_MOV, I_MOVT, I_CLR, I_UNDEF, I_LOADG, I_LOADT, I_LOADM, I_STOREM, I_STOREN,
    I_ADD, I_SUB, I_MUL, I_BIN, I_CMP, I_AUG, I_NEG, I_UNARY, I_NOT,
    I_JMP, I_JF, I_JT, I_JNONE, I_JNOTNONE,
    I_JLT, I_JLE, I_JGT, I_JGE, I_JEQ, I_JNE, I_JCMP,
    I_GETATTR, I_SETATTR, I_GETIDX, I_SETIDX, I_GETSLICE, I_MKSLICE,
    I_CALL, I_CALLM, I_CALLX, I_CALLMX, I_SUPER,
    I_LIST, I_TUPLE, I_SET, I_DICT, I_FSTR, I_FMT, I_JOIN, I_LAMBDA, I_GENINST, I_RANGE,
    I_APPEND, I_SETADD, I_DICTPUT, I_UNPACK, I_COERCE, I_ZERO, I_AWAIT,
    I_ITER, I_ITERCALL, I_ITERTO, I_NEXT, I_ITEREND, I_NEXTR,
    I_RET, I_RETNONE, I_RAISE
};

struct Ins {
    uint16_t op;
    uint16_t k = 0;          // operator, znacznik albo liczba argumentów
    int32_t a = 0, b = 0, c = 0;   // rejestry; ujemne = stała (Fr::at)
    int32_t line = 0;
    int32_t hint = -1;       // pamięć podręczna instrukcji (indeks w VmCode::ac albo liczba zmiennych modułu)
    Node* n = nullptr;
};

// Pole obiektu: pozycja w InstanceObj::fields zapamiętana dla klasy (pozycja jest zawsze sprawdzana).
struct AttrCache {
    ClassObj* cls = nullptr;
    ClassObj* from = nullptr;        // klasa, z której kodu sprawdzono dostęp
    uint32_t version = 0;
    int32_t idx = 0;
    uint8_t set = 0;                 // zapis: 1 = pole bez ograniczeń, type = jego typ
    TypeNode* type = nullptr;
    const Value* method = nullptr;   // wywołanie: metoda klasy
    size_t miss = SIZE_MAX;          // nazwa spoza funkcji: w module o tylu zmiennych jej nie ma (jest wbudowana)
};

struct NoVm {};                      // funkcji nie da się przetłumaczyć

} // namespace

struct VmCode {
    std::vector<Ins> ins;
    std::vector<Value> consts;       // od końca: stała o numerze -1 jest ostatnia
    std::vector<AttrCache> ac;
    std::vector<std::pair<TypeNode*, int>> types;   // I_COERCE: typ i nazwa zmiennej
    int nregs = 0, nparams = 0;
    bool typed = false;              // któryś parametr ma typ
    Env* okClosure = nullptr;        // zasięg definicji, dla którego funkcja jest zawsze gotowa (nie metoda)
    bool definesNew = false;         // tworzy zmienne lokalne (znaczenie w funkcjach zagnieżdżonych)
    bool method = false;
    std::vector<int> assumed;        // metoda: nazwy uznane za lokalne, więc obiekt nie może mieć takich pól
    ClassObj* okCls = nullptr;       // ostatnia klasa, dla której to sprawdzono
    uint32_t okVersion = 0;
    size_t okFields = 0;
    int okLast = -1;
    bool okResult = false;
};

namespace {

// ======================================================================= tłumaczenie
struct Loc { int name; int reg; bool maybe = false, isConst = false, heavy = false; TypeNode* type = nullptr; };

bool usesName(Node* n, int name) {           // czy w poddrzewie występuje nazwa (także jako cel przypisania)
    if (!n) return false;
    if (n->k == NK::Name && n->name == name) return true;
    if (n->k == NK::Walrus && n->name == name) return true;
    for (Node* c : {n->a, n->b, n->c, n->d}) if (usesName(c, name)) return true;
    for (Node* c : n->list) if (usesName(c, name)) return true;
    for (Node* c : n->list2) if (usesName(c, name)) return true;
    if (n->fn) {
        if (usesName(n->fn->body, name)) return true;
        for (auto& p : n->fn->params) if (usesName(p.deflt, name)) return true;
    }
    return false;
}
bool typeUses(TypeNode* t, const std::string& name) {
    if (!t) return false;
    if (t->name == name) return true;
    for (auto* x : t->args) if (typeUses(x, name)) return true;
    for (auto* x : t->alts) if (typeUses(x, name)) return true;
    return false;
}
bool hasCall(Node* n) {
    if (!n) return false;
    if (n->k == NK::Call || n->k == NK::Attr || n->k == NK::Await) return true;
    for (Node* c : {n->a, n->b, n->c, n->d}) if (hasCall(c)) return true;
    for (Node* c : n->list) if (hasCall(c)) return true;
    for (Node* c : n->list2) if (hasCall(c)) return true;
    return false;
}
// nazwy, którym ta metoda (albo inna metoda klasy) przypisuje pole przez this.nazwa = ...
void fieldWrites(Node* n, std::unordered_set<int>& out) {
    if (!n) return;
    auto target = [&](Node* t) { if (t && t->k == NK::Attr) out.insert(t->name); };
    if (n->k == NK::Assign) for (Node* t : n->list) { target(t); if (t->k == NK::Tuple || t->k == NK::List) for (Node* x : t->list) target(x); }
    if (n->k == NK::AugAssign) target(n->a);
    for (Node* c : {n->a, n->b, n->c, n->d}) fieldWrites(c, out);
    for (Node* c : n->list) fieldWrites(c, out);
    for (Node* c : n->list2) fieldWrites(c, out);
    if (n->fn) fieldWrites(n->fn->body, out);
}

struct Comp {
    Interp& I;
    FunctionObj* f;
    FuncDecl* d;
    VmCode& out;
    InstanceObj* self = nullptr;
    std::vector<std::vector<Loc>> scopes;
    int next = 0, line = 0;
    std::unordered_map<int64_t, int> intConst;
    std::unordered_set<int> written;         // pola przypisywane przez this.x w metodach klasy
    struct Loop { int label; std::vector<size_t> brk, cont; };
    std::vector<Loop> loops;

    Comp(Interp& i, FunctionObj* fn, VmCode& c) : I(i), f(fn), d(fn->decl), out(c) {}

    // ---- pomocnicze
    int tmp(int n = 1) { int r = next; next += n; if (next > out.nregs) out.nregs = next; return r; }
    size_t emit(uint16_t op, int a = 0, int b = 0, int c = 0, Node* n = nullptr, int k = 0) {
        Ins i;
        i.op = op; i.k = (uint16_t)k; i.a = a; i.b = b; i.c = c; i.n = n; i.line = n ? n->line : line;
        out.ins.push_back(i);
        return out.ins.size() - 1;
    }
    size_t emitC(uint16_t op, int a, int b, int c, Node* n, int k = 0) {      // z pamięcią podręczną pola
        size_t i = emit(op, a, b, c, n, k);
        out.ins[i].hint = (int)out.ac.size();
        out.ac.emplace_back();
        return i;
    }
    int here() const { return (int)out.ins.size(); }
    void patch(size_t i) { out.ins[i].a = here(); }
    void patch(const std::vector<size_t>& v) { for (size_t i : v) patch(i); }
    int konst(Value v) {
        if (v.isInt()) {
            auto it = intConst.find(v.i);
            if (it != intConst.end()) return it->second;
            intConst[v.i] = -(int)out.consts.size() - 1;
        }
        out.consts.push_back(std::move(v));
        return -(int)out.consts.size();
    }
    Loc* find(int name) {
        for (size_t i = scopes.size(); i-- > 0;)
            for (size_t j = scopes[i].size(); j-- > 0;) if (scopes[i][j].name == name) return &scopes[i][j];
        return nullptr;
    }
    // zmienna w bieżącym bloku; rejestr = następny wolny
    Loc& define(int name) {
        for (auto& l : scopes.back()) if (l.name == name) { l.type = nullptr; l.isConst = false; return l; }
        scopes.back().push_back(Loc{name, tmp()});
        return scopes.back().back();
    }
    void push() { scopes.emplace_back(); }
    void pop() {      // obiekty zmiennych bloku są zwalniane przy wyjściu z niego
        for (auto& l : scopes.back()) if (l.heavy) emit(I_CLR, l.reg);
        scopes.pop_back();
    }

    // ---- wyrażenia: wynik to rejestr zmiennej, stała (ujemna) albo rejestr tymczasowy (want, gdy podany)
    int dst(int want) { return want >= 0 ? want : tmp(); }
    void to(Node* e, int reg) {
        const int s = next;
        int r = ex(e, reg);
        if (r != reg) emit(r >= s ? I_MOVT : I_MOV, reg, r);
        next = s;
    }
    int ex(Node* e, int want = -1) {
        switch (e->k) {
            case NK::Int: case NK::Float: case NK::Str: {
                Value v;
                try { v = I.eval(e, f->closure); } catch (AxThrow&) { throw NoVm{}; }
                return konst(std::move(v));
            }
            case NK::None: case NK::Ellipsis: return konst(Value());
            case NK::True: return konst(Value::boolean(true));
            case NK::False: return konst(Value::boolean(false));
            case NK::Name: {
                Loc* l = find(e->name);
                if (l && !l->maybe) return l->reg;
                int r = dst(want);
                if (l) emitC(I_LOADM, r, l->reg, 0, e);
                else if (out.method) emitC(I_LOADT, r, 0, 0, e);
                else emitC(I_LOADG, r, 0, 0, e);
                return r;
            }
            case NK::Binary: {
                if (e->flag2) throw NoVm{};
                int s = next, a = ex(e->a), b = ex(e->b);
                next = s;
                int r = dst(want);
                emit(e->op == OP_ADD ? I_ADD : e->op == OP_SUB ? I_SUB : e->op == OP_MUL ? I_MUL : I_BIN, r, a, b, e, e->op);
                return r;
            }
            case NK::Compare: {
                if (e->names.size() == 1) {
                    int s = next, a = ex(e->list[0]), b = ex(e->list[1]);
                    next = s;
                    int r = dst(want);
                    emit(I_CMP, r, a, b, e, e->names[0]);
                    return r;
                }
                return viaJump(e, want);
            }
            case NK::Not: {
                int s = next, a = ex(e->a);
                next = s;
                int r = dst(want);
                emit(I_NOT, r, a);
                return r;
            }
            case NK::Unary: {
                if (e->op == OP_NEG && (e->a->k == NK::Int || e->a->k == NK::Float)) {
                    int c = ex(e->a);
                    const Value v = out.consts[(size_t)(-c - 1)];
                    if (v.isInt() && v.i != INT64_MIN) return konst(Value::integer(-v.i));
                    if (v.isFloat()) return konst(Value::flt(-v.f));
                }
                int s = next, a = ex(e->a);
                next = s;
                int r = dst(want);
                emit(e->op == OP_NEG ? I_NEG : I_UNARY, r, a, 0, e, e->op);
                return r;
            }
            case NK::And: case NK::Or: {
                int r = tmp();
                to(e->a, r);
                size_t j = emit(e->k == NK::Or ? I_JT : I_JF, 0, r);
                to(e->b, r);
                patch(j);
                return r;
            }
            case NK::Coalesce: {
                int r = tmp();
                to(e->a, r);
                size_t j = emit(I_JNOTNONE, 0, r);
                to(e->b, r);
                patch(j);
                return r;
            }
            case NK::Ternary: {
                int r = tmp();
                std::vector<size_t> no;
                cond(e->b, false, no);
                to(e->a, r);
                size_t j = emit(I_JMP);
                patch(no);
                to(e->c, r);
                patch(j);
                return r;
            }
            case NK::Attr: {
                int s = next, o = ex(e->a);
                next = s;
                int r = dst(want);
                emitC(I_GETATTR, r, o, 0, e);
                return r;
            }
            case NK::Index: return index(e, want);
            case NK::Call: return call(e, want);
            case NK::Tuple: case NK::List: case NK::Set: {
                int s = next, base = seq(e->list);
                next = s;
                int r = dst(want);
                emit(e->k == NK::Tuple ? I_TUPLE : e->k == NK::List ? I_LIST : I_SET, r, base, (int)e->list.size(), e, starred(e->list));
                return r;
            }
            case NK::Dict: {
                int s = next, base = tmp((int)e->list.size() * 2);
                for (size_t i = 0; i < e->list.size(); i++) {
                    if (e->list[i]) { int s2 = next; to(e->list[i], base + (int)i * 2); next = s2; }
                    int s2 = next;
                    to(e->list2[i], base + (int)i * 2 + 1);
                    next = s2;
                }
                next = s;
                int r = dst(want);
                emit(I_DICT, r, base, (int)e->list.size(), e);
                return r;
            }
            case NK::FStr: return fstr(e, want);
            case NK::ListComp: case NK::GenComp: case NK::SetComp: case NK::DictComp: {
                int r = tmp();
                emit(e->k == NK::SetComp ? I_SET : e->k == NK::DictComp ? I_DICT : I_LIST, r, 0, 0, nullptr);
                compFor(e, 0, r);
                return r;
            }
            case NK::Lambda: {
                // tylko funkcje, które nie korzystają ze zmiennych tej funkcji
                if (out.method || !e->fn) throw NoVm{};
                for (auto& sc : scopes) for (auto& l : sc) {
                    if (usesName(e->fn->body, l.name)) throw NoVm{};
                    for (auto& p : e->fn->params) if (usesName(p.deflt, l.name) || typeUses(p.type, nameOf(l.name))) throw NoVm{};
                }
                int r = dst(want);
                emit(I_LAMBDA, r, 0, 0, e);
                return r;
            }
            case NK::GenericInst: {
                for (auto& sc : scopes) for (auto& l : sc) for (auto* t : e->type->args) if (typeUses(t, nameOf(l.name))) throw NoVm{};
                int s = next, a = ex(e->a);
                next = s;
                int r = dst(want);
                emit(I_GENINST, r, a, 0, e);
                return r;
            }
            case NK::Range: {
                int s = next, base = tmp(3);
                rangeArgs(e, base);
                next = s;
                int r = dst(want);
                emit(I_RANGE, r, base, 0, e, e->flag);
                return r;
            }
            case NK::Await: {
                int s = next, a = ex(e->a);
                next = s;
                int r = dst(want);
                emit(I_AWAIT, r, a, 0, e);
                return r;
            }
            default: throw NoVm{};
        }
    }
    void rangeArgs(Node* e, int base) {
        to(e->a, base);
        to(e->b, base + 1);
        if (e->c) to(e->c, base + 2); else emit(I_MOV, base + 2, konst(Value::integer(1)));
    }
    static int starred(const std::vector<Node*>& v) { for (Node* x : v) if (x->k == NK::Starred) return 1; return 0; }
    // kolejne wyrażenia w kolejnych rejestrach (Starred: sama wartość, rozwija ją instrukcja)
    int seq(const std::vector<Node*>& v) {
        int base = tmp((int)v.size());
        for (size_t i = 0; i < v.size(); i++) {
            int s = next;
            to(v[i]->k == NK::Starred ? v[i]->a : v[i], base + (int)i);
            next = s;
        }
        return base;
    }
    int viaJump(Node* e, int) {
        int r = tmp();
        std::vector<size_t> no;
        cond(e, false, no);
        emit(I_MOV, r, konst(Value::boolean(true)));
        size_t j = emit(I_JMP);
        patch(no);
        emit(I_MOV, r, konst(Value::boolean(false)));
        patch(j);
        return r;
    }
    // skok do js, gdy wartość logiczna wyrażenia == when
    void cond(Node* e, bool when, std::vector<size_t>& js) {
        const int s = next;
        if (e->k == NK::Not) { cond(e->a, !when, js); return; }
        if (e->k == NK::And || e->k == NK::Or) {
            if ((e->k == NK::Or) == when) { cond(e->a, when, js); cond(e->b, when, js); }
            else {
                std::vector<size_t> skip;
                cond(e->a, !when, skip);
                cond(e->b, when, js);
                patch(skip);
            }
            return;
        }
        if (e->k == NK::Compare && e->names.size() == 1) {
            int a = ex(e->list[0]), b = ex(e->list[1]);
            js.push_back(cmpJump(e->names[0], a, b, when, e));
            next = s;
            return;
        }
        if (e->k == NK::Compare) {      // łańcuch: każda strona obliczana raz
            std::vector<size_t> no;
            int a = ex(e->list[0]);
            for (size_t i = 0; i < e->names.size(); i++) {
                int b = ex(e->list[i + 1]);
                no.push_back(cmpJump(e->names[i], a, b, false, e));
                a = b;
            }
            if (!when) js.insert(js.end(), no.begin(), no.end());
            else { js.push_back(emit(I_JMP)); patch(no); }
            next = s;
            return;
        }
        int a = ex(e);
        js.push_back(emit(when ? I_JT : I_JF, 0, a));
        next = s;
    }
    size_t cmpJump(int op, int a, int b, bool when, Node* n) {
        uint16_t o = op == OP_LT ? I_JLT : op == OP_LE ? I_JLE : op == OP_GT ? I_JGT : op == OP_GE ? I_JGE : op == OP_EQ ? I_JEQ : op == OP_NE ? I_JNE : I_JCMP;
        size_t j = emit(o, 0, a, b, n, when);
        out.ins[j].hint = op;
        return j;
    }
    int sliceRegs(Node* k) {
        int base = tmp(3), i = 0;
        for (Node* x : {k->a, k->b, k->c}) {
            if (x) to(x, base + i); else emit(I_MOV, base + i, konst(Value()));
            i++;
        }
        return base;
    }
    int keyOf(Node* e) {          // klucz indeksu: A[i] albo krotka A[i, 0:2]
        if (e->list.size() == 1) {
            if (e->list[0]->k == NK::Slice) throw NoVm{};
            return ex(e->list[0]);
        }
        int base = tmp((int)e->list.size());
        for (size_t i = 0; i < e->list.size(); i++) {
            int s = next;
            Node* k = e->list[i];
            if (k->k == NK::Slice) { int b = sliceRegs(k); emit(I_MKSLICE, base + (int)i, b); }
            else to(k, base + (int)i);
            next = s;
        }
        int r = tmp();
        emit(I_TUPLE, r, base, (int)e->list.size(), nullptr);
        return r;
    }
    int index(Node* e, int want) {
        int s = next, o = ex(e->a), r;
        if (e->list.size() == 1 && e->list[0]->k == NK::Slice) {
            int b = sliceRegs(e->list[0]);
            next = s;
            r = dst(want);
            emit(I_GETSLICE, r, o, b, e);
            return r;
        }
        int k = keyOf(e);
        next = s;
        r = dst(want);
        emit(I_GETIDX, r, o, k, e);
        return r;
    }
    int args(Node* e) {           // argumenty w kolejnych rejestrach
        int base = tmp((int)e->list.size());
        for (size_t i = 0; i < e->list.size(); i++) { int s = next; to(e->list[i]->a, base + (int)i); next = s; }
        return base;
    }
    int call(Node* e, int want) {
        static const int superName = intern("super");
        Node* cal = e->a;
        const int s = next, n = (int)e->list.size();
        if (n > 200) throw NoVm{};
        const bool plain = plainArgs(e);
        int r;
        if (cal->k == NK::Attr) {
            if (cal->a->k == NK::Call && cal->a->a->k == NK::Name && cal->a->a->name == superName) {
                if (!cal->a->list.empty()) throw NoVm{};
                int base = args(e);
                next = s;
                r = dst(want);
                emit(I_SUPER, r, base, 0, e);
                return r;
            }
            int base = tmp();
            to(cal->a, base);
            size_t none = 0;
            if (cal->flag) none = emit(I_JNONE, 0, base);
            args(e);
            next = s;
            r = cal->flag ? tmp() : dst(want);        // przy ?. wynik trafia do rejestru z obu gałęzi
            emitC(plain ? I_CALLM : I_CALLMX, r, base, n, e);
            if (cal->flag) {
                size_t j = emit(I_JMP);
                patch(none);
                emit(I_MOV, r, konst(Value()));
                patch(j);
            }
            return r;
        }
        int base = tmp();
        to(cal, base);
        args(e);
        next = s;
        r = dst(want);
        emit(plain ? I_CALL : I_CALLX, r, base, n, e);
        return r;
    }
    int fstr(Node* e, int want) {
        int s = next, parts = 0;
        bool effects = false;
        for (Node* p : e->list) if (p->k != NK::Str) { if (parts++ && hasCall(p->a)) effects = true; }
        int base = tmp(std::max(parts, 1)), i = 0;
        for (Node* p : e->list) {
            if (p->k == NK::Str) continue;
            int s2 = next;
            if (effects) { int v = ex(p->a); emit(I_FMT, base + i, v, 0, p); }      // tekst powstaje przed obliczeniem dalszych części
            else to(p->a, base + i);
            next = s2;
            i++;
        }
        next = s;
        int r = dst(want);
        emit(effects ? I_JOIN : I_FSTR, r, base, 0, e);
        return r;
    }
    void compFor(Node* e, size_t idx, int acc) {
        if (idx == e->list.size()) {
            int s = next;
            if (e->k == NK::DictComp) {
                int k = ex(e->a);
                int v = ex(e->b);
                emit(I_DICTPUT, acc, k, v, e);
            } else { int v = ex(e->a); emit(e->k == NK::SetComp ? I_SETADD : I_APPEND, acc, v, 0, e); }
            next = s;
            return;
        }
        Node* cf = e->list[idx];
        const int s = next, it = iterOpen(cf->b);
        push();
        int v = loopVar(cf->a), top = here();
        size_t end = emit(I_NEXT, 0, v, it, cf);
        bindLoop(cf->a, v);
        std::vector<size_t> skip;
        for (Node* c : cf->list) cond(c, false, skip);
        compFor(e, idx + 1, acc);
        patch(skip);
        pop();
        emit(I_JMP, top);
        patch(end);
        emit(I_ITEREND, 0, 0, it);
        next = s;
    }

    // ---- pętle
    int iterOpen(Node* src) {
        const int it = tmp(5), s = next;         // rejestry iteratora są zajęte do końca pętli
        if (src->k == NK::Range) { int b = tmp(3); rangeArgs(src, b); emit(I_ITERTO, 0, b, it, src, src->flag); }
        else if (src->k == NK::Call && src->a->k == NK::Name && plainArgs(src) && src->list.size() >= 1 && src->list.size() <= 3 && !find(src->a->name)) {
            int b = tmp();                              // być może range(...): bez tworzenia obiektu
            to(src->a, b);
            args(src);
            emit(I_ITERCALL, (int)src->list.size(), b, it, src);
        } else { int v = ex(src); emit(I_ITER, 0, v, it, src); }
        next = s;
        return it;
    }
    int loopVar(Node* t) {
        if (t->k == NK::Name) { return define(t->name).reg; }
        return tmp();
    }
    void bindLoop(Node* t, int v) { if (t->k != NK::Name) assign(t, v, true); }

    // ---- przypisania
    bool fieldish(int name) {        // czy w metodzie `name = ...` może oznaczać pole obiektu
        if (!self) return true;
        if (self->field(name) || self->cls->lookup(name) || written.count(name)) return true;
        for (auto& x : self->cls->fields) if (x.name == name) return true;
        return false;
    }
    // cel przypisania: rejestr zmiennej, do której można obliczyć wartość od razu (albo -1)
    static bool singleWrite(Node* e) {
        switch (e->k) {
            case NK::Binary: case NK::Call: case NK::Attr: case NK::Index: case NK::Unary: case NK::Not: return e->k != NK::Call || !(e->a->k == NK::Attr && e->a->flag);
            case NK::Compare: return e->names.size() == 1;
            case NK::Tuple: case NK::List: case NK::Dict: case NK::Set: case NK::FStr: return true;
            default: return false;
        }
    }
    static bool light(Node* e) {     // wynik nie trzyma zasobów, które trzeba zwolnić zaraz za blokiem
        return e->k == NK::Int || e->k == NK::Float || e->k == NK::Binary || e->k == NK::Compare || e->k == NK::Str || e->k == NK::FStr ||
               e->k == NK::Unary || e->k == NK::Not || e->k == NK::True || e->k == NK::False || e->k == NK::None;
    }
    void assignName(int name, Node* value, Node* at) {
        Loc* l = find(name);
        const int s = next;
        if (l && !l->maybe) {
            if (l->isConst) throw NoVm{};
            if (!light(value)) l->heavy = true;
            const int reg = l->reg;
            TypeNode* type = l->type;
            int r = singleWrite(value) ? ex(value, reg) : ex(value);
            if (r != reg) emit(r >= s ? I_MOVT : I_MOV, reg, r);
            if (type) coerce(reg, type, name, at);
            next = s;
            return;
        }
        if (!l && !out.method) {     // nowa zmienna: wartość liczona od razu w jej rejestrze
            int r = tmp();
            to(value, r);
            next = s;
            Loc& nl = define(name);
            nl.heavy = !light(value);
            if (nl.reg != r) throw NoVm{};
            out.definesNew = true;
            return;
        }
        int t = tmp();
        to(value, t);
        store(name, t, at);
        if (find(name) && find(name)->reg != t) next = std::max(s, find(name)->reg + 1);
        else next = s + 1;
    }
    // zapis wartości z rejestru v (tymczasowego) do zmiennej
    void store(int name, int v, Node* at) {
        Loc* l = find(name);
        if (l && l->isConst) throw NoVm{};
        if (l) {
            l->heavy = true;
            if (l->maybe) { emitC(I_STOREM, l->reg, v, 0, at); return; }
            if (l->type) coerce(v, l->type, name, at);
            emit(I_MOVT, l->reg, v);
            return;
        }
        out.definesNew = true;
        Loc& nl = define(name);
        nl.heavy = true;
        if (!out.method) { emit(I_MOVT, nl.reg, v); return; }
        if (fieldish(name)) {
            nl.maybe = true;
            emit(I_UNDEF, nl.reg);
            emitC(I_STOREM, nl.reg, v, 0, at);
        } else {
            if (std::find(out.assumed.begin(), out.assumed.end(), name) == out.assumed.end()) out.assumed.push_back(name);
            emitC(I_STOREN, nl.reg, v, 0, at);
        }
    }
    void coerce(int reg, TypeNode* t, int name, Node* at) {
        size_t i = emit(I_COERCE, reg, 0, 0, at);
        out.types.push_back({t, name});
        out.ins[i].hint = (int)out.types.size() - 1;
    }
    // v: rejestr z wartością; fresh: cel w nagłówku pętli (zawsze nowa zmienna)
    void assign(Node* t, int v, bool fresh) {
        const int s = next;
        switch (t->k) {
            case NK::Name:
                if (fresh) { Loc& l = define(t->name); l.heavy = true; emit(I_MOV, l.reg, v); return; }
                { int x = tmp(); emit(I_MOV, x, v); int keep = next; store(t->name, x, t); if (next == keep) next = s; }
                return;
            case NK::Attr: {
                if (fresh) throw NoVm{};
                int o = ex(t->a);
                emitC(I_SETATTR, o, v, 0, t);
                next = s;
                return;
            }
            case NK::Index: {
                if (fresh) throw NoVm{};
                int o = ex(t->a), k = keyOf(t);
                emit(I_SETIDX, o, k, v, t);
                next = s;
                return;
            }
            case NK::Tuple: case NK::List: {
                int n = (int)t->list.size(), star = 0;
                for (int i = 0; i < n; i++) if (t->list[(size_t)i]->k == NK::Starred) star = i + 1;
                int base = tmp(std::max(n, 1));
                emit(I_UNPACK, base, v, n, t, star);
                for (int i = 0; i < n; i++) {
                    Node* x = t->list[(size_t)i];
                    assign(x->k == NK::Starred ? x->a : x, base + i, fresh);
                }
                return;              // nowe zmienne leżą nad rejestrami roboczymi; zwolni je koniec instrukcji lub bloku
            }
            default: throw NoVm{};
        }
    }
    bool definesNames(Node* t) {
        if (t->k == NK::Name) { return !find(t->name); }
        if (t->k == NK::Starred) return definesNames(t->a);
        if (t->k == NK::Tuple || t->k == NK::List) for (Node* x : t->list) if (definesNames(x)) return true;
        return false;
    }

    // ---- instrukcje
    void block(Node* b, bool scope) {
        const int s = next;
        if (scope) push();
        for (Node* x : b->list) stmt(x);
        if (scope) { pop(); next = s; }
    }
    void stmt(Node* s) {
        line = s->line;
        const int save = next;
        switch (s->k) {
            case NK::Pass: return;
            case NK::ExprStmt: {
                int r = ex(s->a);
                if (r >= save && s->a->k == NK::Call) emit(I_CLR, r);
                next = save;
                return;
            }
            case NK::Assign: {
                if (s->list.size() == 1 && s->list[0]->k == NK::Name) { assignName(s->list[0]->name, s->a, s->list[0]); return; }
                Node* t0 = s->list[0];
                bool news = false;
                for (Node* t : s->list) news = news || definesNames(t);
                // a, b = b, a: bez tworzenia krotki
                if (s->list.size() == 1 && t0->k == NK::Tuple && s->a->k == NK::Tuple && t0->list.size() == s->a->list.size()) {
                    bool simple = true;
                    for (Node* x : t0->list) if (x->k == NK::Starred) simple = false;
                    for (Node* x : s->a->list) if (x->k == NK::Starred) simple = false;
                    if (simple) {
                        int base = seq(s->a->list);
                        for (size_t i = 0; i < t0->list.size(); i++) {
                            Node* x = t0->list[i];
                            Loc* l = x->k == NK::Name ? find(x->name) : nullptr;
                            if (l && !l->maybe && !l->type && !l->isConst) { l->heavy = true; emit(I_MOVT, l->reg, base + (int)i); }
                            else assign(x, base + (int)i, false);
                        }
                        if (!news) next = save;
                        return;
                    }
                }
                int v = ex(s->a);
                for (Node* t : s->list) assign(t, v, false);
                if (!news) next = save;
                return;
            }
            case NK::AugAssign: {
                Node* t = s->a;
                if (t->k == NK::Name) {
                    Loc* l = find(t->name);
                    if (l && !l->maybe && !l->isConst) {
                        l->heavy = l->heavy || !light(s->b);
                        const int reg = l->reg;
                        TypeNode* type = l->type;
                        const int r = ex(s->b);
                        emit(I_AUG, reg, r, 0, s, s->op);
                        if (type) coerce(reg, type, t->name, s);
                        next = save;
                        return;
                    }
                    int cur = tmp();
                    to(t, cur);
                    int r = ex(s->b);
                    emit(I_AUG, cur, r, 0, s, s->op);
                    next = cur + 1;
                    const bool fresh = !l;
                    store(t->name, cur, t);
                    if (!fresh) next = save;
                    return;
                }
                if (t->k == NK::Attr) {
                    int o = ex(t->a), cur = tmp();
                    emitC(I_GETATTR, cur, o, 0, t, 1);
                    int r = ex(s->b);
                    emit(I_AUG, cur, r, 0, s, s->op);
                    emitC(I_SETATTR, o, cur, 0, t);
                    next = save;
                    return;
                }
                if (t->k == NK::Index) {
                    int o = ex(t->a), k = keyOf(t), cur = tmp();
                    emit(I_GETIDX, cur, o, k, t);
                    int r = ex(s->b);
                    emit(I_AUG, cur, r, 0, s, s->op);
                    emit(I_SETIDX, o, k, cur, t);
                    next = save;
                    return;
                }
                throw NoVm{};
            }
            case NK::Decl: {
                int t = tmp();
                if (s->a) to(s->a, t); else emit(I_ZERO, t, 0, 0, s);
                if (s->type) {
                    for (auto& sc : scopes) for (auto& l : sc) if (typeUses(s->type, nameOf(l.name))) throw NoVm{};
                    coerce(t, s->type, s->name, s);
                }
                next = save;
                for (auto& l : scopes.back()) if (l.name == s->name && l.maybe) throw NoVm{};
                Loc& l = define(s->name);
                l.heavy = true;
                l.isConst = s->flag;
                l.type = s->flag ? nullptr : s->type;
                if (l.reg != t) emit(I_MOVT, l.reg, t);
                out.definesNew = true;
                return;
            }
            case NK::Return:
                if (!s->a) emit(I_RETNONE);
                else { int r = ex(s->a); emit(I_RET, 0, r); }
                next = save;
                return;
            case NK::Raise: {
                int e = -1, c = -1;
                if (s->a) { e = tmp(); to(s->a, e); }
                if (s->b) { c = tmp(); to(s->b, c); }
                emit(I_RAISE, 0, s->a ? e : 0, s->b ? c : 0, s, (s->a ? 1 : 0) | (s->b ? 2 : 0));
                next = save;
                return;
            }
            case NK::If: {
                std::vector<size_t> ends;
                for (size_t i = 0; i < s->list.size(); i++) {
                    std::vector<size_t> no;
                    cond(s->list[i], false, no);
                    block(s->list2[i], true);
                    if (i + 1 < s->list.size() || s->c) ends.push_back(emit(I_JMP));
                    patch(no);
                }
                if (s->c) block(s->c, true);
                patch(ends);
                next = save;
                return;
            }
            case NK::Block:
                block(s, !(s->flag2 || !s->flag));
                return;
            case NK::While: {
                std::vector<size_t> no;
                cond(s->a, false, no);
                const int body = here();
                loops.push_back(Loop{s->name, {}, {}});
                block(s->b, true);
                Loop lp = std::move(loops.back());
                loops.pop_back();
                patch(lp.cont);
                line = s->line;
                // warunek powtórzony na końcu pętli: jeden skok na obieg
                std::vector<size_t> again;
                cond(s->a, true, again);
                for (size_t j : again) out.ins[j].a = body;
                patch(no);
                if (s->c) block(s->c, true);
                patch(lp.brk);
                next = save;
                return;
            }
            case NK::For: {
                int it = iterOpen(s->b);
                push();
                int v = loopVar(s->a), top = here();
                size_t end = emit(I_NEXT, 0, v, it, s);
                bindLoop(s->a, v);
                loops.push_back(Loop{s->name, {}, {}});
                block(s->c, false);
                Loop lp = std::move(loops.back());
                loops.pop_back();
                patch(lp.cont);
                pop();
                emit(I_NEXTR, top + 1, v, it, s);      // następny element i skok na początek ciała
                patch(end);
                emit(I_ITEREND, 0, 0, it);
                if (s->d) {
                    block(s->d, true);
                    if (!lp.brk.empty()) {
                        size_t j = emit(I_JMP);
                        patch(lp.brk);
                        emit(I_ITEREND, 0, 0, it);
                        patch(j);
                    }
                } else for (size_t j : lp.brk) out.ins[j].a = (int)out.ins.size() - 1;
                next = save;
                return;
            }
            case NK::Break: case NK::Continue: {
                Loop* lp = nullptr;
                for (size_t i = loops.size(); i-- > 0 && !lp;) if (s->name < 0 || loops[i].label == s->name) lp = &loops[i];
                if (!lp) throw NoVm{};
                size_t j = emit(I_JMP);
                (s->k == NK::Break ? lp->brk : lp->cont).push_back(j);
                return;
            }
            default: throw NoVm{};
        }
    }
    void run() {
        out.method = d->isMethod;
        push();
        out.nparams = (int)d->params.size();
        for (auto& p : d->params) { define(p.name); if (p.type) out.typed = true; }
        if (d->exprBody) { int r = ex(d->body); emit(I_RET, 0, r); }
        else { block(d->body, false); emit(I_RETNONE); }
        std::reverse(out.consts.begin(), out.consts.end());
    }
};

} // namespace

// ======================================================================= wykonywanie
namespace {

// Iterator pętli for: pięć kolejnych rejestrów (pierwszy trzyma obiekt, pozostałe liczby).
struct It {
    Value* r;
    Value& src() const { return r[0]; }
    int64_t& i() const { return r[1].i; }
    int64_t& n() const { return r[2].i; }
    int64_t& step() const { return r[3].i; }
    int64_t& kind() const { return r[4].i; }
    void reset() const {             // w rejestrach mogły zostać obiekty tymczasowe
        r[0] = Value();
        for (int i = 1; i < 5; i++) r[i] = Value::integer(0);
    }
};
enum : uint8_t { IT_RANGE, IT_LIST, IT_TUPLE, IT_STEP, IT_FILE, IT_STR };

struct Fr {
    Interp& I;
    FunctionObj* f;
    VmCode* c;
    Value* R;
    const Value* K;              // za ostatnią stałą: stała -1 to K[-1]
    Value ret;
    const Value& at(int r) const { return (r < 0 ? K : R)[r]; }
};

// `out` może trzymać obiekt; wartość nie jest obiektem
AX_INLINE void putInt(Value& out, int64_t v) { if (out.t == Value::T::Obj) { Object* o = out.o.p; out.setInt(v); ptrRelease(o); } else out.setInt(v); }
AX_INLINE void putFlt(Value& out, double v) { if (out.t == Value::T::Obj) { Object* o = out.o.p; out.setFlt(v); ptrRelease(o); } else out.setFlt(v); }
AX_INLINE void putBool(Value& out, bool v) { if (out.t == Value::T::Obj) { Object* o = out.o.p; out.setBool(v); ptrRelease(o); } else out.setBool(v); }
AX_INLINE bool isTrue(Interp& I, const Value& v) { return v.isBool() ? v.b : v.isInt() ? v.i != 0 : I.truthy(v); }

// zasięg metody dla rzadkich przypadków obsługiwanych przez interpreter drzewa (tylko this)
EnvRef thisEnv(Fr& fr) {
    EnvRef e = newEnv(fr.f->closure, true);
    e->fn = fr.f->decl;
    e->ownerClass = fr.f->owner;
    if (fr.c->method) e->add(fr.f->decl->params[0].name, fr.R[0]);
    return e;
}

const Value* outerFast(Fr& fr, Ins& in) {
    const int name = in.n->name;
    Env* x = fr.f->closure.get();
    while (x && x->classBody) { if (x->find(name)) return nullptr; x = x->parent.get(); }
    if (!x || x->fn || !x->boundary || !x->parent || x->parent->parent) return nullptr;
    AttrCache& ac = fr.c->ac[(size_t)in.hint];
    if (ac.miss != x->vars.size()) {
        if (Var* v = x->find(name, in.n->hint)) return &v->v;
        ac.miss = x->vars.size();
    }
    Var* v = x->parent->find(name, in.c);
    return v ? &v->v : nullptr;
}
AX_NOINLINE void loadOuter(Fr& fr, Ins& in, Value& out) {
    if (const Value* v = outerFast(fr, in)) { out = *v; return; }
    if (const Value* v = fr.f->closure->classBody ? nullptr : peekName(fr.I, in.n, fr.f->closure.get())) { out = *v; return; }
    out = fr.I.lookup(in.n->name, fr.f->closure, in.n);
}
AX_INLINE Value* cachedField(InstanceObj* inst, int name, AttrCache& ac) {
    auto& fs = inst->fields;
    if ((size_t)ac.idx < fs.size() && fs[(size_t)ac.idx].first == name) return &fs[(size_t)ac.idx].second;
    for (size_t i = 0; i < fs.size(); i++) if (fs[i].first == name) { ac.idx = (int32_t)i; return &fs[i].second; }
    return nullptr;
}
// czy kod tej funkcji ma dostęp do składowej (wynik pamiętany dla klasy obiektu i klasy wywołującej)
AX_INLINE bool mayAccess(Fr& fr, ClassObj* c, int name, AttrCache& ac) {
    if (!c->anyAccess) return true;
    ClassObj* from = fr.f->owner ? fr.f->owner : fr.I.currentClass();
    if (ac.cls == c && ac.from == from && ac.version == g_classVersion) return true;
    if (!fr.I.accessOk(c, name, from)) return false;
    ac.cls = c; ac.from = from; ac.version = g_classVersion; ac.set = 0;
    return true;
}
// nazwa, która nie jest zmienną metody: pole lub składowa this, potem zasięg definicji klasy
AX_NOINLINE void loadThis(Fr& fr, Ins& in, Value& out) {
    const Value& self = fr.R[0];
    if (isKind(self, Kind::Instance)) {
        auto* inst = as<InstanceObj>(self);
        AttrCache& ac = fr.c->ac[(size_t)in.hint];
        if (Value* v = inst->cls->builtinBase ? nullptr : cachedField(inst, in.n->name, ac))
            if (mayAccess(fr, inst->cls, in.n->name, ac)) { out = *v; return; }
        if (inst->cls->builtinBase || inst->field(in.n->name) || inst->cls->lookup(in.n->name)) {
            out = fr.I.lookup(in.n->name, thisEnv(fr), in.n);
            return;
        }
    }
    loadOuter(fr, in, out);
}
// this.name = v (także niejawnie); false = zapis przez Interp::setAttr
AX_INLINE bool storeField(Fr& fr, InstanceObj* inst, int name, Value& v, AttrCache& ac) {
    ClassObj* c = inst->cls;
    if (ac.set && ac.cls == c && ac.version == g_classVersion && (!c->anyAccess || ac.from == fr.f->owner)) {
        if ((size_t)ac.idx < inst->fields.size() && inst->fields[(size_t)ac.idx].first == name && (!ac.type || coerceFast(v, ac.type))) {
            inst->fields[(size_t)ac.idx].second = std::move(v);
            return true;
        }
    }
    if (!setFieldFast(fr.I, inst, name, v)) return false;
    if (c->anyAccess && !fr.f->owner) return true;
    ac.set = 1; ac.cls = c; ac.version = g_classVersion; ac.from = fr.f->owner; ac.type = nullptr;
    for (size_t i = 0; i < inst->fields.size(); i++) if (inst->fields[i].first == name) ac.idx = (int32_t)i;
    for (auto& fi : c->fields) if (fi.name == name) { ac.type = fi.type; break; }
    return true;
}

// Pozostałe działania dwuargumentowe. false = wyjątek w pending.
AX_NOINLINE bool slowBin(Fr& fr, const Ins& in, int op, int dst, const Value& a, const Value& b, bool inplace) {
    if (op == OP_ADD && isKind(a, Kind::Str) && isKind(b, Kind::Str)) {
        const std::string &x = as<StrObj>(a)->s, &y = as<StrObj>(b)->s;
        std::string s;
        s.reserve(x.size() + y.size());
        s.append(x).append(y);
        fr.R[dst] = mkStr(std::move(s));
        return true;
    }
    fr.I.curLine = in.line;
    Value r = fr.I.binopE(op, a, b, inplace);
    if (r.isErr()) return false;
    fr.R[dst] = std::move(r);
    return true;
}
AX_NOINLINE int slowCmp(Fr& fr, const Ins& in, int op, const Value& a, const Value& b, Value* out) {   // -1 = wyjątek
    if ((op == OP_EQ || op == OP_NE) && isKind(a, Kind::Str) && isKind(b, Kind::Str)) {
        const bool r = (as<StrObj>(a)->s == as<StrObj>(b)->s) == (op == OP_EQ);
        if (out) putBool(*out, r);
        return out ? 0 : r;
    }
    fr.I.curLine = in.line;
    Value r = fr.I.binopE(op, a, b);
    if (r.isErr()) return -1;
    if (!out) return fr.I.truthy(r) ? 1 : 0;
    if (r.isBool() || isKind(r, Kind::Matrix) || isTensor(r)) *out = std::move(r);
    else *out = Value::boolean(fr.I.truthy(r));
    return 0;
}

AX_NOINLINE bool getAttr(Fr& fr, const Ins& in, const Value& o, Value& out) {
    Interp& I = fr.I;
    Node* e = in.n;
    if (isKind(o, Kind::Instance)) {
        auto* inst = as<InstanceObj>(o);
        if (!inst->cls->anyAccess && !inst->field(e->name)) {
            const Value* m = inst->cls->lookup(e->name);
            if (m && isKind(*m, Kind::Property)) {
                I.curLine = in.line;
                Value r = I.propertyGetE(*m, o);
                if (r.isErr()) return false;
                out = std::move(r);
                return true;
            }
        }
    }
    if (e->flag && !in.k && o.isNone()) { out = Value(); return true; }
    I.curLine = in.line;
    Value r = I.getAttrE(o, e->name);
    if (r.isErr()) return false;
    out = std::move(r);
    return true;
}

AX_NOINLINE bool getIdx(Fr& fr, const Ins& in, const Value& o, const Value& k, Value& out) {
    fr.I.curLine = in.line;
    if (isKind(o, Kind::Dict)) if (Value* v = as<DictObj>(o)->find(k)) { Value x = *v; out = std::move(x); return true; }
    Value r = fr.I.getItemE(o, k);
    if (r.isErr()) return false;
    out = std::move(r);
    return true;
}
AX_NOINLINE void setIdx(Fr& fr, const Ins& in, const Value& o, const Value& k, const Value& v) {
    fr.I.curLine = in.line;
    if (isKind(o, Kind::Dict) && !as<DictObj>(o)->keyT && !as<DictObj>(o)->valT) as<DictObj>(o)->set(k, v);
    else fr.I.setItem(o, k, v);
}

NativeFn lenFn = nullptr, appendFn = nullptr, absFn = nullptr, minFn = nullptr, maxFn = nullptr;
ClassObj *rangeCls = nullptr, *strCls = nullptr;

AX_INLINE bool lenFast(const Value& v, int64_t& n) {
    if (!v.isObj()) return false;
    switch (v.o->kind) {
        case Kind::List: n = (int64_t)as<ListObj>(v)->items.size(); return true;
        case Kind::Tuple: n = (int64_t)as<TupleObj>(v)->items.size(); return true;
        case Kind::Dict: n = (int64_t)as<DictObj>(v)->count; return true;
        case Kind::Str: n = (int64_t)utf8Length(as<StrObj>(v)->s); return true;
        default: return false;
    }
}

bool finish(Value&& r, Value& out) {
    if (r.isErr()) return false;
    out = std::move(r);
    return true;
}
AX_NOINLINE bool callOther(Fr& fr, const Ins& in, Value& f, Value* a, int n, Value& out) {
    ArgsLease l;
    auto& pos = l.a->pos;
    pos.reserve((size_t)n);
    for (int i = 0; i < n; i++) pos.push_back(std::move(a[i]));
    fr.I.curLine = in.line;
    if (isKind(f, Kind::Builtin)) { auto* b = as<BuiltinObj>(f); return finish(b->fn(fr.I, b->data, *l.a), out); }
    return finish(fr.I.callE(f, *l.a), out);
}
// Wartość domyślna, którą można wstawić bez obliczania w zasięgu funkcji.
bool constDefault(Interp& I, Node* n, Value& out) {
    if (!n) return false;
    switch (n->k) {
        case NK::None: out = Value(); return true;
        case NK::True: case NK::False: out = Value::boolean(n->k == NK::True); return true;
        case NK::Int: case NK::Float: case NK::Str: break;
        case NK::Unary: if (n->op == OP_NEG && (n->a->k == NK::Int || n->a->k == NK::Float) && n->a->s.empty()) break; return false;
        default: return false;
    }
    if (n->k != NK::Str && n->k != NK::Unary && !n->s.empty()) return false;
    if (n->k == NK::Str && n->flag) return false;
    out = I.eval(n, I.builtins);
    return true;
}
// Brakujące argumenty (wartości domyślne) i nazwane: wartości w kolejności parametrów. call = nullptr: same pozycyjne.
// false = przypadek (także błędny) dla Interp::callFunctionE; argumenty pozostają wtedy nietknięte.
constexpr int kMaxArgs = 12;
bool fillArgs(Interp& I, FuncDecl* d, Value* argv, int have, Node* call, Value* vals) {
    const int n = (int)d->params.size();
    if (n > kMaxArgs) return false;
    int src[kMaxArgs];
    for (int i = 0; i < n; i++) src[i] = -1;
    if (call) {
        int p = have;
        for (size_t i = 0; i < call->list.size(); i++) {
            Node* a = call->list[i];
            int at = -1;
            if (a->k == NK::ArgPos) at = p++;
            else if (a->k == NK::ArgKw) { for (int j = 0; j < n; j++) if (d->params[(size_t)j].name == a->name && !d->params[(size_t)j].posOnly) at = j; }
            else return false;
            if (at < have || at >= n || src[at] >= 0) return false;
            src[at] = (int)i;
        }
    }
    for (int i = have; i < n; i++) if (src[i] < 0 && !constDefault(I, d->params[(size_t)i].deflt, argv[i])) return false;
    for (int i = have; i < n; i++) if (src[i] >= 0) argv[i] = std::move(vals[src[i]]);
    return true;
}

// Tworzenie obiektu zwykłej klasy lub struktury: przygotowane raz pola domyślne i konstruktor.
struct CtorPlan {
    uint32_t version = 0;
    bool ok = false, complete = false;
    std::vector<std::pair<int, Value>> defaults;
    const Value* init = nullptr;
    size_t cap = 0;                  // liczba pól poprzedniego obiektu (rezerwacja miejsca)
};
CtorPlan* makePlan(Interp& I, ClassObj* c) {
    static const int initId = intern("__init__");
    auto p = std::make_shared<CtorPlan>();
    c->ctorPlan = p;
    p->version = g_classVersion;
    p->complete = c->complete;        // metody abstrakcyjne sprawdza pierwszy obiekt, tworzony ogólną ścieżką
    if (!c->complete || c->ctor || c->builtinBase || (c->flavor != ClassFlavor::Class && c->flavor != ClassFlavor::Struct)) return p.get();
    if (!c->typeParams.empty() || c->genericBase || !I.classBindings(c).empty()) return p.get();
    p->init = c->lookup(initId);
    if (p->init && !isKind(*p->init, Kind::Function)) return p.get();
    if (!p->init && c->fields.empty()) return p.get();
    try {
        for (auto& f : c->fields) {
            Value v;
            if (f.deflt) {
                if (!constDefault(I, f.deflt, v)) return p.get();
                if (f.type) v = I.coerce(v, f.type, c->defEnv, "");
            } else if (c->flavor == ClassFlavor::Struct) {
                v = I.zeroValue(f.type);
                if (v.isObj() && !isKind(v, Kind::Str)) return p.get();
            } else continue;
            bool dup = false;
            for (auto& d : p->defaults) if (d.first == f.name) { d.second = v; dup = true; }
            if (!dup) p->defaults.emplace_back(f.name, std::move(v));
        }
    } catch (AxThrow&) { return p.get(); }       // błąd zgłosi ogólna ścieżka
    p->cap = c->fields.size();
    p->ok = true;
    return p.get();
}
// 1 = gotowe, 0 = trzeba użyć Interp::instantiateE, -1 = wyjątek w pending
int construct(Fr& fr, const Ins& in, Value* base, int n, Value& out) {
    Interp& I = fr.I;
    auto* c = as<ClassObj>(base[0]);
    if (c->ctor || c->flavor > ClassFlavor::Struct) return 0;
    auto* p = static_cast<CtorPlan*>(c->ctorPlan.get());
    if (!p || p->version != g_classVersion || p->complete != c->complete) p = makePlan(I, c);
    if (!p->ok) return 0;
    FunctionObj* fo = nullptr;
    VmCode* code = nullptr;
    if (p->init) {
        fo = as<FunctionObj>(*p->init);
        if (!plainFunction(fo) || !fo->decl->isMethod || (size_t)n + 1 > fo->decl->params.size() || fo->decl->params.size() > (size_t)kMaxArgs) return 0;
    } else if ((size_t)n > c->fields.size()) return 0;
    auto inst = makeObj<InstanceObj>(c, base[0].o);
    inst->fields.reserve(p->cap);
    for (auto& d : p->defaults) inst->fields.push_back(d);
    if (!p->init) {
        for (int i = 0; i < n; i++) {
            auto& f = c->fields[(size_t)i];
            Value v = base[i + 1];
            if (f.type && !coerceFast(v, f.type)) return 0;
            inst->setField(f.name, std::move(v));
        }
        for (auto& f : c->fields) if (!inst->field(f.name)) return 0;
        out = Value::obj(std::move(inst));
        return 1;
    }
    const size_t np = fo->decl->params.size();
    Value argv[kMaxArgs];
    argv[0] = Value::obj(inst);
    if ((size_t)n + 1 < np && !fillArgs(I, fo->decl, argv, n + 1, nullptr, nullptr)) return 0;
    if (!(code = vmReady(I, fo, argv))) return 0;
    for (int i = 1; i <= n; i++) argv[i] = std::move(base[i]);
    I.curLine = in.line;
    if (vmCall(I, fo, code, argv).isErr()) return -1;
    if (inst->fields.size() > p->cap) p->cap = inst->fields.size();
    out = Value::obj(std::move(inst));
    return 1;
}

AX_NOINLINE bool callValue(Fr& fr, const Ins& in, Value* base, int n, Value& out) {
    Value& f = base[0];
    if (f.isObj()) switch (f.o->kind) {
        case Kind::Function: {
            auto* fo = as<FunctionObj>(f);
            if (auto* c = static_cast<VmCode*>(fo->decl->vm))      // najczęstszy przypadek: funkcja już przetłumaczona
                if (c->okClosure == fo->closure.get() && n == c->nparams && fo->overloads.empty() && fo->typeBindings.empty() && fr.I.vmFree()) {
                    fr.I.curLine = in.line;
                    return finish(vmCall(fr.I, fo, c, base + 1), out);
                }
            if (auto* c = static_cast<VmCode*>(fo->decl->vm))      // brakujące argumenty: wartości domyślne prosto do okna rejestrów
                if (c->okClosure == fo->closure.get() && n < c->nparams && fo->overloads.empty() && fo->typeBindings.empty() && fr.I.vmFree() &&
                    base + 1 + c->nregs <= fr.I.vs.end) {
                    int i = n;
                    while (i < c->nparams && constDefault(fr.I, fo->decl->params[(size_t)i].deflt, base[1 + i])) i++;
                    if (i == c->nparams) { fr.I.curLine = in.line; return finish(vmCall(fr.I, fo, c, base + 1), out); }
                    for (; i > n; i--) base[i] = Value();
                }
            const size_t np = fo->decl->params.size();
            if (fo->decl->vmState == 2 || (size_t)n > np || !plainFunction(fo)) break;
            if ((size_t)n == np) {
                if (VmCode* c = vmReady(fr.I, fo, base + 1)) { fr.I.curLine = in.line; return finish(vmCall(fr.I, fo, c, base + 1), out); }
                break;
            }
            Value argv[kMaxArgs];
            if (fo->decl->isMethod || !fillArgs(fr.I, fo->decl, argv, n, nullptr, nullptr)) break;
            VmCode* c = vmReady(fr.I, fo, argv);
            if (!c) break;
            for (int i = 0; i < n; i++) argv[i] = std::move(base[i + 1]);
            fr.I.curLine = in.line;
            return finish(vmCall(fr.I, fo, c, argv), out);
        }
        case Kind::Builtin: {
            const NativeFn fn = as<BuiltinObj>(f)->fn;
            const Value &x = base[1], &y = base[2];
            if (n == 1 && fn == lenFn) {
                int64_t len;
                if (lenFast(x, len)) { putInt(out, len); return true; }
            } else if (n == 1 && fn == absFn) {
                if (x.isInt() && x.i != INT64_MIN) { putInt(out, x.i < 0 ? -x.i : x.i); return true; }
                if (x.isFloat()) { putFlt(out, std::fabs(x.f)); return true; }
            } else if (n == 2 && (fn == minFn || fn == maxFn)) {
                if (x.isInt() && y.isInt()) { putInt(out, fn == minFn ? (y.i < x.i ? y.i : x.i) : (y.i > x.i ? y.i : x.i)); return true; }
                if (x.isFloat() && y.isFloat()) { putFlt(out, fn == minFn ? (y.f < x.f ? y.f : x.f) : (y.f > x.f ? y.f : x.f)); return true; }
            }
            break;
        }
        case Kind::Class: {
            auto* c = as<ClassObj>(f);
            if (c == strCls && n == 1 && base[1].isInt()) {
                char buf[24];
                auto r = std::to_chars(buf, buf + sizeof buf, base[1].i);
                out = mkStr(std::string(buf, r.ptr));
                return true;
            }
            if (int r = construct(fr, in, base, n, out)) return r > 0;
            break;
        }
        default: break;
    }
    return callOther(fr, in, f, base + 1, n, out);
}
AX_NOINLINE bool callMethod(Fr& fr, Ins& in, Value* base, int n, Value& out) {
    Interp& I = fr.I;
    Node* e = in.n;
    const int name = e->a->name;
    Value& obj = base[0];
    if (obj.isObj()) {
        const Kind k = obj.o->kind;
        if (k == Kind::Instance) {
            auto* inst = as<InstanceObj>(obj);
            ClassObj* cls = inst->cls;
            AttrCache& ac = fr.c->ac[(size_t)in.hint];
            if (ac.cls != cls || ac.version != g_classVersion || !ac.set) {
                ac.cls = cls; ac.version = g_classVersion; ac.set = 1; ac.from = nullptr;
                ac.method = cls->lookup(name);
                if (ac.method && !(isKind(*ac.method, Kind::Function) && I.classBindings(cls).empty())) ac.method = nullptr;
            }
            if (ac.method && !inst->field(name)) {
                auto* fo = as<FunctionObj>(*ac.method);
                FuncDecl* d = fo->decl;
                if (d->isMethod && (size_t)n + 1 == d->params.size() && d->vmState != 2 && plainFunction(fo))
                    if (VmCode* c = vmReady(I, fo, base)) {
                        I.curLine = in.line;
                        I.checkNeeds(d);
                        if (cls->anyAccess) {
                            ClassObj* from = fr.f->owner ? fr.f->owner : I.currentClass();
                            if (!ac.from || ac.from != from) { I.checkAccess(cls, name, from); ac.from = from; }
                        }
                        const Value keep = *ac.method;       // metodę można podmienić w czasie jej działania
                        return finish(vmCall(I, fo, c, base), out);
                    }
            }
        } else if (k == Kind::List || k == Kind::Dict || k == Kind::Str || k == Kind::Set || k == Kind::Tuple) {
            if (e->cacheKind != (uint8_t)k + 1) {
                NativeFn fn;
                if (I.builtinMethod(obj, name, fn)) { e->cfn = (void (*)())fn; e->cacheKind = (uint8_t)k + 1; }
            }
            if (e->cacheKind == (uint8_t)k + 1) {
                const NativeFn fn = (NativeFn)e->cfn;
                if (n == 1 && fn == appendFn && !as<ListObj>(obj)->elem) {
                    as<ListObj>(obj)->items.push_back(std::move(base[1]));
                    out = Value();
                    return true;
                }
                ArgsLease l;
                for (int i = 1; i <= n; i++) l.a->pos.push_back(std::move(base[i]));
                I.curLine = in.line;
                return finish(fn(I, std::move(obj), *l.a), out);
            }
        }
    }
    ArgsLease l;
    for (int i = 1; i <= n; i++) l.a->pos.push_back(std::move(base[i]));
    I.curLine = in.line;
    Value o = std::move(obj);
    return finish(I.callMethodE(o, name, *l.a), out);
}
// argumenty nazwane, * i **: wartości są w rejestrach, a ich rodzaj w węzłach
void buildArgs(Fr& fr, Node* call, Value* v, Args& a) {
    for (size_t i = 0; i < call->list.size(); i++) {
        Node* arg = call->list[i];
        switch (arg->k) {
            case NK::ArgKw: a.kw.emplace_back(arg->name, std::move(v[i])); break;
            case NK::ArgStar: fr.I.iterate(v[i], [&](const Value& x) { a.pos.push_back(x); return true; }); break;
            case NK::ArgDStar:
                if (!isKind(v[i], Kind::Dict)) fr.I.raise("TypeError", "argument '**' musi być słownikiem");
                as<DictObj>(v[i])->each([&](const Value& k, const Value& x) {
                    if (!isKind(k, Kind::Str)) fr.I.raise("TypeError", "klucze '**' muszą być tekstami");
                    a.kw.emplace_back(intern(as<StrObj>(k)->s), x);
                });
                break;
            default: a.pos.push_back(std::move(v[i])); break;
        }
    }
}
AX_NOINLINE bool callArgs(Fr& fr, const Ins& in, Value* base, Value& out) {
    if (in.op == I_CALLX && isKind(base[0], Kind::Function)) {
        auto* fo = as<FunctionObj>(base[0]);
        if (fo->decl->vmState != 2 && !fo->decl->isMethod && plainFunction(fo)) {
            Value argv[kMaxArgs];
            VmCode* c = vmReady(fr.I, fo, argv);
            if (c && fillArgs(fr.I, fo->decl, argv, 0, in.n, base + 1)) { fr.I.curLine = in.line; return finish(vmCall(fr.I, fo, c, argv), out); }
        }
    }
    ArgsLease l;
    buildArgs(fr, in.n, base + (in.op == I_SUPER ? 0 : 1), *l.a);
    fr.I.curLine = in.line;
    if (in.op == I_SUPER) return finish(fr.I.superCallE(in.n->a, *l.a), out);
    Value f = std::move(base[0]);
    if (in.op == I_CALLMX) return finish(fr.I.callMethodE(f, in.n->a->name, *l.a), out);
    return finish(fr.I.callE(f, *l.a), out);
}

AX_NOINLINE bool build(Fr& fr, const Ins& in) {
    Interp& I = fr.I;
    Value* b = fr.R + in.b;
    Value out;
    auto fill = [&](std::vector<Value>& items) {
        items.reserve((size_t)in.c);
        for (int i = 0; i < in.c; i++) {
            if (in.k && in.n->list[(size_t)i]->k == NK::Starred) { auto v = I.toVector(b[i]); items.insert(items.end(), v.begin(), v.end()); }
            else items.push_back(std::move(b[i]));
        }
    };
    switch (in.op) {
        case I_LIST: { auto l = makeObj<ListObj>(); fill(l->items); out = Value::obj(l); break; }
        case I_TUPLE: {
            auto t = makeObj<TupleObj>();
            fill(t->items);
            if (in.n && !in.n->names.empty() && in.n->names.size() == t->items.size()) t->names = in.n->names;
            out = Value::obj(t);
            break;
        }
        case I_SET: {
            auto s = makeObj<SetObj>();
            std::vector<Value> items;
            fill(items);
            for (auto& v : items) { I.hashValue(v); s->d.set(v, Value()); }
            out = Value::obj(s);
            break;
        }
        case I_DICT: {
            auto d = makeObj<DictObj>();
            for (int i = 0; i < in.c; i++) {
                if (in.n->list[(size_t)i]) { I.hashValue(b[2 * i]); d->set(b[2 * i], b[2 * i + 1]); continue; }
                if (!isKind(b[2 * i + 1], Kind::Dict)) I.raise("TypeError", "'**' w słowniku wymaga słownika");
                as<DictObj>(b[2 * i + 1])->each([&](const Value& k, const Value& v) { d->set(k, v); });
            }
            out = Value::obj(d);
            break;
        }
        default: break;
    }
    fr.R[in.a] = std::move(out);
    return true;
}

void appendInt(std::string& s, int64_t v) { char buf[24]; auto r = std::to_chars(buf, buf + sizeof buf, v); s.append(buf, r.ptr); }
void appendPart(Interp& I, std::string& out, Node* part, const Value& v) {      // jak NK::FStr w evalSlow
    if (part->op == 'r' || part->op == 'a') out += I.format(mkStr(I.repr(v)), part->s);
    else if (part->op == 's') out += I.format(mkStr(I.str(v)), part->s);
    else if (part->s.empty() && v.isInt()) appendInt(out, v.i);
    else if (part->s.empty() && isKind(v, Kind::Str)) out += as<StrObj>(v)->s;
    else out += I.format(v, part->s);
}
AX_NOINLINE void fstring(Fr& fr, const Ins& in) {
    std::string s;
    int i = in.b;
    for (Node* p : in.n->list) {
        if (p->k == NK::Str) s += p->s;
        else if (in.op == I_JOIN) s += as<StrObj>(fr.R[i++])->s;
        else appendPart(fr.I, s, p, fr.R[i++]);
    }
    fr.R[in.a] = mkStr(std::move(s));
}

AX_NOINLINE void unpackTo(Fr& fr, const Ins& in) {
    Interp& I = fr.I;
    const Value src = fr.at(in.b);
    Value* d = fr.R + in.a;
    const size_t n = (size_t)in.c;
    std::vector<Value> copy;
    const std::vector<Value>* items;
    if (isKind(src, Kind::Tuple)) items = &as<TupleObj>(src)->items;
    else { copy = I.toVector(src); items = &copy; }
    if (!in.k) {
        if (items->size() != n)
            I.raise("ValueError", "rozpakowanie: oczekiwano " + std::to_string(n) + " wartości, otrzymano " + std::to_string(items->size()));
        for (size_t i = 0; i < n; i++) d[i] = (*items)[i];
        return;
    }
    if (items->size() < n - 1) I.raise("ValueError", "za mało wartości do rozpakowania");
    const size_t star = (size_t)in.k - 1, after = n - star - 1, m = items->size();
    for (size_t i = 0; i < star; i++) d[i] = (*items)[i];
    d[star] = mkList(std::vector<Value>(items->begin() + (std::ptrdiff_t)star, items->end() - (std::ptrdiff_t)after));
    for (size_t i = 0; i < after; i++) d[star + 1 + i] = (*items)[m - after + i];
}

void openRange(It it, int64_t lo, int64_t hi, int64_t st) {
    it.reset();
    it.kind() = IT_RANGE;
    it.i() = lo; it.step() = st;
    it.n() = st > 0 ? (lo < hi ? (int64_t)(((uint64_t)hi - (uint64_t)lo + (uint64_t)st - 1) / (uint64_t)st) : 0)
                  : (lo > hi ? (int64_t)(((uint64_t)lo - (uint64_t)hi + (0 - (uint64_t)st) - 1) / (0 - (uint64_t)st)) : 0);
}
AX_NOINLINE void openIter(Fr& fr, It it, const Value& v) {
    it.reset();
    if (isKind(v, Kind::Range)) { auto* r = as<RangeObj>(v); openRange(it, r->start, r->stop, r->step); return; }
    if (isKind(v, Kind::List)) { it.kind() = IT_LIST; it.src() = v; return; }
    if (isKind(v, Kind::Tuple)) { it.kind() = IT_TUPLE; it.src() = v; return; }
    if (isKind(v, Kind::File)) {
        if (!as<FileObj>(v)->fp) fr.I.raise("ValueError", "operacja na zamkniętym pliku");
        it.kind() = IT_FILE; it.src() = v;
        return;
    }
    if (isKind(v, Kind::Str)) {      // znaki ASCII bez tworzenia tekstów; inne przez listę znaków
        const std::string& s = as<StrObj>(v)->s;
        if (std::all_of(s.begin(), s.end(), [](char c) { return (unsigned char)c < 128; })) { it.kind() = IT_STR; it.src() = v; return; }
    }
    GenIter g;
    fr.I.iterOpen(g, v);
    it.kind() = isKind(g.src, Kind::Tuple) ? IT_TUPLE : isKind(g.src, Kind::List) ? IT_LIST : IT_STEP;
    if (isKind(g.src, Kind::Range)) { openIter(fr, it, g.src); return; }
    it.n() = g.next;
    it.src() = std::move(g.src);
}
AX_NOINLINE int stepOther(Fr& fr, It it, Value& out) {          // 1 = wartość, 0 = koniec, -1 = wyjątek
    if (it.kind() == IT_STR) {
        const std::string& s = as<StrObj>(it.src())->s;
        if ((size_t)it.i() >= s.size()) return 0;
        out = charStr((unsigned char)s[(size_t)it.i()++]);
        return 1;
    }
    if (it.kind() == IT_FILE) {
        auto* fo = as<FileObj>(it.src());
        if (!fo->fp) return 0;
        std::string line;
        int c;
        while ((c = std::fgetc(fo->fp)) != EOF) { line += (char)c; if (c == '\n') break; }
        if (line.empty()) return 0;
        out = mkStr(std::move(line));
        return 1;
    }
    Value x;
    int r;
    if (it.n()) r = fr.I.iterNext(it.src(), x) ? 1 : 0;
    else r = fr.I.genNextE(as<GeneratorObj>(it.src()), Value(), x);
    if (r > 0) out = std::move(x);
    return r;
}
AX_INLINE int stepIter(Fr& fr, It it, Value& out) {
    if (it.kind() == IT_RANGE) {
        if (it.n() <= 0) return 0;
        it.n()--;
        putInt(out, it.i());
        it.i() = (int64_t)((uint64_t)it.i() + (uint64_t)it.step());
        return 1;
    }
    if (it.kind() <= IT_TUPLE) {
        auto& items = it.kind() == IT_LIST ? as<ListObj>(it.src())->items : as<TupleObj>(it.src())->items;
        if ((size_t)it.i() >= items.size()) return 0;
        out = items[(size_t)it.i()++];
        return 1;
    }
    return stepOther(fr, it, out);
}

AX_NOINLINE void storeName(Fr& fr, Ins& in) {                    // metoda: x = ... trafia do pola albo do zmiennej
    Interp& I = fr.I;
    Value& slot = fr.R[in.a];
    Value& v = fr.R[in.b];
    if (in.op == I_STOREM && !slot.isErr()) { slot = std::move(v); return; }
    I.curLine = in.line;
    const int name = in.n->name;
    if (isKind(fr.R[0], Kind::Instance)) {
        auto* inst = as<InstanceObj>(fr.R[0]);
        AttrCache& ac = fr.c->ac[(size_t)in.hint];
        if (in.op == I_STOREM) {
            if (storeField(fr, inst, name, v, ac)) return;
            EnvRef e = thisEnv(fr);
            if (I.assignThisField(e.get(), name, v)) return;
            I.warnFieldTypo(e.get(), name);
        } else {
            // nazwa uznana za lokalną: pole mogło powstać już w czasie tego wywołania
            if (cachedField(inst, name, ac)) { I.setAttr(fr.R[0], name, v); }
            else if (!ac.set) { ac.set = 1; I.warnFieldTypo(thisEnv(fr).get(), name); }
        }
    }
    slot = std::move(v);
}

AX_NOINLINE bool raiseIt(Fr& fr, const Ins& in) {                // jak NK::Raise w execInner
    static const int causeId = intern("__cause__"), contextId = intern("__context__");
    Interp& I = fr.I;
    I.curLine = in.line;
    if (!(in.k & 1)) {
        if (I.handling.empty()) I.raise("RuntimeError", "brak aktywnego wyjątku do ponownego zgłoszenia");
        I.pending = I.handling.back();
        return false;
    }
    Value e = std::move(fr.R[in.b]);
    if (isKind(e, Kind::Class)) { Args a; e = I.callE(e, a); if (e.isErr()) return false; }
    if ((in.k & 2) && isKind(e, Kind::Instance)) {
        Value cause = std::move(fr.R[in.c]);
        if (isKind(cause, Kind::Class)) { Args a; cause = I.call(cause, a); }
        as<InstanceObj>(e)->setField(causeId, cause);
    } else if (!I.handling.empty() && isKind(e, Kind::Instance)) as<InstanceObj>(e)->setField(contextId, I.handling.back());
    (void)I.failValue(std::move(e));
    return false;
}

// Rzadsze instrukcje. false = wyjątek w pending.
AX_NOINLINE bool other(Fr& fr, Ins& in) {
    Interp& I = fr.I;
    Value* R = fr.R;
    switch (in.op) {
        case I_NEG: case I_UNARY: {
            const Value& v = fr.at(in.b);
            I.curLine = in.line;
            if (in.op == I_NEG && v.isFloat()) { putFlt(R[in.a], -v.f); return true; }
            if (in.op == I_NEG && v.isInt() && v.i != INT64_MIN) { putInt(R[in.a], -v.i); return true; }
            Value r = I.unop(in.k, v);
            return finish(std::move(r), R[in.a]);
        }
        case I_GETSLICE: {
            I.curLine = in.line;
            Value r = I.getSlice(fr.at(in.b), R[in.c], R[in.c + 1], R[in.c + 2]);
            return finish(std::move(r), R[in.a]);
        }
        case I_MKSLICE: {
            auto sl = makeObj<SliceObj>();
            sl->lo = std::move(R[in.b]); sl->hi = std::move(R[in.b + 1]); sl->step = std::move(R[in.b + 2]);
            R[in.a] = Value::obj(sl);
            return true;
        }
        case I_LIST: case I_TUPLE: case I_SET: case I_DICT: return build(fr, in);
        case I_FSTR: case I_JOIN: fstring(fr, in); return true;
        case I_FMT: { std::string s; appendPart(I, s, in.n, fr.at(in.b)); R[in.a] = mkStr(std::move(s)); return true; }
        case I_LAMBDA: R[in.a] = Value::obj(makeObj<FunctionObj>(in.n->fn, fr.f->closure)); return true;
        case I_GENINST: { Value r = I.specialize(fr.at(in.b), in.n->type->args, fr.f->closure); R[in.a] = std::move(r); return true; }
        case I_RANGE: { Value r = I.makeRange(R[in.b], R[in.b + 1], R[in.b + 2], in.k != 0); return finish(std::move(r), R[in.a]); }
        case I_ZERO: R[in.a] = I.zeroValue(in.n->type); return true;
        case I_AWAIT: { Value t = fr.at(in.b); I.curLine = in.line; return finish(schedAwait(I, t), R[in.a]); }
        case I_SETADD: I.hashValue(fr.at(in.b)); as<SetObj>(R[in.a])->d.set(fr.at(in.b), Value()); return true;
        case I_DICTPUT: I.hashValue(fr.at(in.b)); as<DictObj>(R[in.a])->set(fr.at(in.b), fr.at(in.c)); return true;
        case I_UNPACK: I.curLine = in.line; unpackTo(fr, in); return true;
        case I_COERCE: {
            auto& t = fr.c->types[(size_t)in.hint];
            I.curLine = in.line;
            R[in.a] = I.coerce(R[in.a], t.first, fr.f->closure, nameOf(t.second).c_str());
            return true;
        }
        case I_ITER: I.curLine = in.line; openIter(fr, It{R + in.c}, fr.at(in.b)); return true;
        case I_ITERCALL: {
            Value* b = R + in.b;
            const int n = in.a;
            if (isKind(b[0], Kind::Class) && as<ClassObj>(b[0]) == rangeCls && b[1].isInt() && (n < 2 || b[2].isInt()) && (n < 3 || (b[3].isInt() && b[3].i != 0))) {
                openRange(It{R + in.c}, n == 1 ? 0 : b[1].i, n == 1 ? b[1].i : b[2].i, n == 3 ? b[3].i : 1);
                return true;
            }
            Value v;
            if (!callValue(fr, in, b, n, v)) return false;
            openIter(fr, It{R + in.c}, v);
            return true;
        }
        case I_ITERTO: {
            Value* b = R + in.b;
            if (b[0].isInt() && b[1].isInt() && b[2].isInt() && b[2].i != 0) {
                openRange(It{R + in.c}, b[0].i, in.k ? (b[2].i > 0 ? b[1].i + 1 : b[1].i - 1) : b[1].i, b[2].i);
                return true;
            }
            I.curLine = in.line;
            Value r = I.makeRange(b[0], b[1], b[2], in.k != 0);
            if (r.isErr()) return false;
            openIter(fr, It{R + in.c}, r);
            return true;
        }
        case I_RAISE: return raiseIt(fr, in);
        case I_SETATTR: { I.curLine = in.line; I.setAttr(fr.at(in.a), in.n->name, fr.at(in.b)); return true; }
        default: I.raise("SyntaxError", "nieobsługiwana instrukcja");
    }
}

#define FAIL_IF(x) do { if (x) return false; } while (0)
#define CMP_JUMP(OPC, EXPR)                                                                  \
    {                                                                                        \
        const Value &x = A(in.b), &y = A(in.c);                                              \
        bool r;                                                                              \
        if (x.t == T::Int && y.t == T::Int) r = x.i EXPR y.i;                                \
        else {                                                                               \
            Value t;                                                                         \
            if (arithFast(OPC, x, y, t)) r = t.b;                                            \
            else { int s = slowCmp(fr, in, OPC, x, y, nullptr); FAIL_IF(s < 0); r = s != 0; }\
        }                                                                                    \
        if (r == (bool)in.k) pc = base + in.a;                                               \
        break;                                                                               \
    }

bool run(Fr& fr) {
    using T = Value::T;
    Interp& I = fr.I;
    Value* const R = fr.R;
    const Value* const K = fr.K;
    Ins* const base = fr.c->ins.data();
    Ins* pc = base;
    auto A = [R, K](int r) -> const Value& { return (r < 0 ? K : R)[r]; };
    for (;;) {
        Ins& in = *pc++;
        switch (in.op) {
            case I_MOV: R[in.a] = A(in.b); break;
            case I_MOVT: R[in.a] = std::move(R[in.b]); break;
            case I_CLR: R[in.a] = Value(); break;
            case I_UNDEF: R[in.a] = Value::err(); break;
            case I_LOADG: {
                if (const Value* v = outerFast(fr, in)) R[in.a] = *v;
                else loadOuter(fr, in, R[in.a]);
                break;
            }
            case I_LOADT: {
                if (isKind(R[0], Kind::Instance)) {
                    auto* inst = as<InstanceObj>(R[0]);
                    AttrCache& ac = fr.c->ac[(size_t)in.hint];
                    if ((size_t)ac.idx < inst->fields.size() && inst->fields[(size_t)ac.idx].first == in.n->name && !inst->cls->builtinBase &&
                        mayAccess(fr, inst->cls, in.n->name, ac)) { R[in.a] = inst->fields[(size_t)ac.idx].second; break; }
                }
                loadThis(fr, in, R[in.a]);
                break;
            }
            case I_LOADM: if (!R[in.b].isErr()) R[in.a] = R[in.b]; else loadThis(fr, in, R[in.a]); break;
            case I_STOREM: case I_STOREN: storeName(fr, in); break;
            case I_ADD: {
                const Value &x = A(in.b), &y = A(in.c);
                int64_t r;
                if (x.t == T::Int && y.t == T::Int && !addOvf(x.i, y.i, r)) putInt(R[in.a], r);
                else if (x.t == T::Float && y.t == T::Float) putFlt(R[in.a], x.f + y.f);
                else { Value t; if (arithFast(OP_ADD, x, y, t)) R[in.a] = std::move(t); else FAIL_IF(!slowBin(fr, in, OP_ADD, in.a, x, y, false)); }
                break;
            }
            case I_SUB: {
                const Value &x = A(in.b), &y = A(in.c);
                int64_t r;
                if (x.t == T::Int && y.t == T::Int && !subOvf(x.i, y.i, r)) putInt(R[in.a], r);
                else if (x.t == T::Float && y.t == T::Float) putFlt(R[in.a], x.f - y.f);
                else { Value t; if (arithFast(OP_SUB, x, y, t)) R[in.a] = std::move(t); else FAIL_IF(!slowBin(fr, in, OP_SUB, in.a, x, y, false)); }
                break;
            }
            case I_MUL: {
                const Value &x = A(in.b), &y = A(in.c);
                if (x.t == T::Float && y.t == T::Float) putFlt(R[in.a], x.f * y.f);
                else { Value t; if (arithFast(OP_MUL, x, y, t)) R[in.a] = std::move(t); else FAIL_IF(!slowBin(fr, in, OP_MUL, in.a, x, y, false)); }
                break;
            }
            case I_BIN: {
                const Value &x = A(in.b), &y = A(in.c);
                Value t;
                if (arithFast(in.k, x, y, t)) R[in.a] = std::move(t); else FAIL_IF(!slowBin(fr, in, in.k, in.a, x, y, false));
                break;
            }
            case I_CMP: {
                const Value &x = A(in.b), &y = A(in.c);
                Value t;
                if (arithFast(in.k, x, y, t)) R[in.a] = std::move(t); else FAIL_IF(slowCmp(fr, in, in.k, x, y, &R[in.a]) < 0);
                break;
            }
            case I_AUG: {
                Value& x = R[in.a];
                const Value& y = A(in.b);
                int64_t r;
                if (x.t == T::Int && y.t == T::Int && in.k == OP_ADD && !addOvf(x.i, y.i, r)) { x.i = r; break; }
                if (x.t == T::Float && y.t == T::Float && in.k == OP_ADD) { x.f += y.f; break; }
                Value t;
                if (arithFast(in.k, x, y, t)) { x = std::move(t); break; }
                // tekst bez innych odwołań: dopisanie w miejscu
                if (in.k == OP_ADD && isKind(x, Kind::Str) && x.o->rc == 1 && isKind(y, Kind::Str)) { as<StrObj>(x)->s += as<StrObj>(y)->s; as<StrObj>(x)->hash = 0; break; }
                FAIL_IF(!slowBin(fr, in, in.k, in.a, x, y, true));
                break;
            }
            case I_NOT: { const bool b = !isTrue(I, A(in.b)); putBool(R[in.a], b); break; }
            case I_JMP: pc = base + in.a; break;
            case I_JF: if (!isTrue(I, A(in.b))) pc = base + in.a; break;
            case I_JT: if (isTrue(I, A(in.b))) pc = base + in.a; break;
            case I_JNONE: if (R[in.b].isNone()) pc = base + in.a; break;
            case I_JNOTNONE: if (!R[in.b].isNone()) pc = base + in.a; break;
            case I_JLT: CMP_JUMP(OP_LT, <)
            case I_JLE: CMP_JUMP(OP_LE, <=)
            case I_JGT: CMP_JUMP(OP_GT, >)
            case I_JGE: CMP_JUMP(OP_GE, >=)
            case I_JEQ: CMP_JUMP(OP_EQ, ==)
            case I_JNE: CMP_JUMP(OP_NE, !=)
            case I_JCMP: {
                int s = slowCmp(fr, in, in.hint, A(in.b), A(in.c), nullptr);
                FAIL_IF(s < 0);
                if ((s != 0) == (bool)in.k) pc = base + in.a;
                break;
            }
            case I_GETATTR: {
                const Value& o = A(in.b);
                if (isKind(o, Kind::Instance)) {
                    auto* inst = as<InstanceObj>(o);
                    AttrCache& ac = fr.c->ac[(size_t)in.hint];
                    if (Value* v = cachedField(inst, in.n->name, ac)) if (mayAccess(fr, inst->cls, in.n->name, ac)) {
                        R[in.a] = *v;       // kopia powstaje przed zwolnieniem poprzedniej wartości, także gdy to ten sam obiekt
                        break;
                    }
                }
                FAIL_IF(!getAttr(fr, in, o, R[in.a]));
                break;
            }
            case I_SETATTR: {
                const Value& o = A(in.a);
                if (isKind(o, Kind::Instance)) {
                    Value v = A(in.b);
                    if (storeField(fr, as<InstanceObj>(o), in.n->name, v, fr.c->ac[(size_t)in.hint])) break;
                }
                FAIL_IF(!other(fr, in));
                break;
            }
            case I_GETIDX: {
                const Value &o = A(in.b), &k = A(in.c);
                if (k.t == T::Int && o.t == T::Obj) {
                    const std::vector<Value>* items = o.o->kind == Kind::List ? &as<ListObj>(o)->items : o.o->kind == Kind::Tuple ? &as<TupleObj>(o)->items : nullptr;
                    if (items) {
                        const int64_t i = k.i < 0 ? k.i + (int64_t)items->size() : k.i;
                        if ((uint64_t)i < (uint64_t)items->size()) {
                            R[in.a] = (*items)[(size_t)i];
                            break;
                        }
                    }
                }
                FAIL_IF(!getIdx(fr, in, o, k, R[in.a]));
                break;
            }
            case I_SETIDX: {
                const Value &o = A(in.a), &k = A(in.b);
                if (k.t == T::Int && isKind(o, Kind::List) && !as<ListObj>(o)->elem) {
                    auto& items = as<ListObj>(o)->items;
                    if ((uint64_t)k.i < (uint64_t)items.size()) { items[(size_t)k.i] = A(in.c); break; }
                }
                setIdx(fr, in, o, k, A(in.c));
                break;
            }
            case I_CALL: FAIL_IF(!callValue(fr, in, R + in.b, in.c, R[in.a])); break;
            case I_CALLM: FAIL_IF(!callMethod(fr, in, R + in.b, in.c, R[in.a])); break;
            case I_CALLX: case I_CALLMX: case I_SUPER: FAIL_IF(!callArgs(fr, in, R + in.b, R[in.a])); break;
            case I_APPEND: as<ListObj>(R[in.a])->items.push_back(A(in.b)); break;
            case I_COERCE: if (!coerceFast(R[in.a], fr.c->types[(size_t)in.hint].first)) FAIL_IF(!other(fr, in)); break;
            case I_NEXT: { int s = stepIter(fr, It{R + in.c}, R[in.b]); FAIL_IF(s < 0); if (!s) pc = base + in.a; break; }
            case I_NEXTR: { int s = stepIter(fr, It{R + in.c}, R[in.b]); FAIL_IF(s < 0); if (s) pc = base + in.a; break; }
            case I_ITEREND: R[in.c] = Value(); break;
            case I_RET: if (in.b >= 0) fr.ret = std::move(R[in.b]); else fr.ret = K[in.b]; return true;
            case I_RETNONE: return true;
            default: FAIL_IF(!other(fr, in)); break;
        }
    }
}

// Okno rejestrów wywołania na stosie Interp::vs; zwalnia je także przy wyjątku.
struct FrameGuard {
    Interp& I;
    Value* R;
    int nr;
    VmStack saved;
    bool pushed = false;
    const std::string* savedFile = nullptr;
    int savedLine = 0;
    void leave() {
        if (!pushed) return;
        pushed = false;
        I.frames.pop_back();
        I.curFile = savedFile;
        I.curLine = savedLine;
    }
    ~FrameGuard() {
        leave();
        for (int i = 0; i < nr; i++) if (R[i].t == Value::T::Obj) { Object* o = R[i].o.p; R[i].t = Value::T::None; ptrRelease(o); }
        if (I.vs.chunk != saved.chunk) std::free(I.vs.chunk);
        I.vs = saved;
    }
};

// Nowy fragment stosu (pierwsze wywołanie w zadaniu albo bardzo głęboka rekurencja).
AX_NOINLINE void growStack(Interp& I, size_t need) {
    const size_t n = std::max<size_t>(need, I.vs.chunk ? 16384 : 4096);
    auto* p = static_cast<Value*>(std::calloc(n, sizeof(Value)));      // same zera to wartości none
    if (!p) throw std::bad_alloc();
    I.vs = VmStack{p, p, p + n};
}

bool closureOk(FunctionObj* f, const VmCode& c) {      // zapis do nowej nazwy nie może trafić do pola otaczającej metody
    if (c.method || !c.definesNew) return true;
    for (Env* q = f->closure.get(); q; q = q->parent.get()) if (q->classBody || (q->boundary && q->fn && q->fn->isMethod)) return false;
    return true;
}

} // namespace

VmCode* vmReadySlow(Interp& I, FunctionObj* f, const Value* argv) {
    FuncDecl* d = f->decl;
    if (!g_vmEnabled || !I.vmFree()) return nullptr;
    InstanceObj* self = nullptr;
    if (d->isMethod) {
        if (d->params.empty() || !isKind(argv[0], Kind::Instance)) return nullptr;
        self = as<InstanceObj>(argv[0]);
        if (!I.classBindings(self->cls).empty()) return nullptr;
    }
    auto* c = static_cast<VmCode*>(d->vm);
    if (!c) {
        if (!lenFn) {
            auto native = [&](const char* name) -> NativeFn {
                Var* v = I.builtins->find(intern(name));
                return v && isKind(v->v, Kind::Builtin) ? as<BuiltinObj>(v->v)->fn : nullptr;
            };
            NativeFn fn;
            lenFn = native("len"); absFn = native("abs"); minFn = native("min"); maxFn = native("max");
            if (I.builtinMethod(mkList(), intern("append"), fn)) appendFn = fn;
            rangeCls = I.cls("range");
            strCls = I.cls("str");
        }
        auto code = std::make_unique<VmCode>();
        const int savedLine = I.curLine;
        try {
            Comp comp(I, f, *code);
            comp.self = self;
            if (self) {
                for (auto& p : d->params) if (p.name < 0) throw NoVm{};
                for (ClassObj* k : self->cls->mro)
                    for (auto& m : k->attrs) {
                        if (isKind(m.second, Kind::Function)) fieldWrites(as<FunctionObj>(m.second)->decl->body, comp.written);
                        if (isKind(m.second, Kind::Function)) for (auto& o : as<FunctionObj>(m.second)->overloads) fieldWrites(as<FunctionObj>(o)->decl->body, comp.written);
                    }
            }
            comp.run();
        } catch (NoVm&) {
            d->vmState = 2;
            I.curLine = savedLine;
            return nullptr;
        }
        I.curLine = savedLine;
        c = code.release();              // żyje tak długo jak drzewo programu (do końca procesu)
        d->vm = c;
        d->vmState = 1;
    }
    if (self && !c->assumed.empty()) {
        const int last = self->fields.empty() ? -1 : self->fields.back().first;
        if (c->okCls != self->cls || c->okVersion != g_classVersion || c->okFields != self->fields.size() || c->okLast != last) {
            c->okCls = self->cls; c->okVersion = g_classVersion; c->okFields = self->fields.size(); c->okLast = last;
            c->okResult = true;
            for (int name : c->assumed) {
                if (self->field(name) || self->cls->lookup(name)) c->okResult = false;
                for (auto& x : self->cls->fields) if (x.name == name) c->okResult = false;
            }
        }
        if (!c->okResult) return nullptr;
    }
    if (!closureOk(f, *c)) return nullptr;
    // zasięg modułu żyje do końca programu, inne mogą zniknąć (i ich adres wrócić z innym znaczeniem)
    if (!c->method && f->closure->parent && !f->closure->parent->parent) c->okClosure = f->closure.get();
    return c;
}

Value vmCall(Interp& I, FunctionObj* f, VmCode* c, Value* argv) {
    FuncDecl* d = f->decl;
    const int np = c->nparams;
    FrameGuard g{I, argv, c->nregs, I.vs};
    // argumenty leżą już w rejestrach wywołującego: okno zaczyna się od nich; pozostałe rejestry są wolne
    if (!(argv >= I.vs.chunk && argv < I.vs.top) || argv + c->nregs > I.vs.end) {
        if (I.vs.top + c->nregs > I.vs.end) growStack(I, (size_t)c->nregs);
        g.R = I.vs.top;
        for (int i = 0; i < np; i++) g.R[i] = std::move(argv[i]);
    }
    Value* const R = g.R;
    I.vs.top = R + c->nregs;
    if (c->typed)
        for (int i = 0; i < np; i++) {
            TypeNode* t = d->params[(size_t)i].type;
            if (t && !coerceFast(R[i], t)) R[i] = I.coerce(R[i], t, f->closure, nameOf(d->params[(size_t)i].name).c_str());
        }
    I.frames.push_back(Frame{f, np && f->owner ? R[0] : Value(), I.curLine, I.curFile});
    g.savedFile = I.curFile;
    g.savedLine = I.curLine;
    g.pushed = true;
    I.curFile = f->closure->file;
    Fr fr{I, f, c, R, c->consts.data() + c->consts.size(), Value()};
    bool ok = false;
    try {
        if (I.frames.size() > 3000) I.checkRecursion();
        ok = run(fr);
    } catch (AxThrow& ex) {
        I.pending = ex.exc;
    }
    g.leave();
    if (!ok) { I.addTrace(I.pending, g.savedFile, g.savedLine, d); return Value::err(); }
    if (d->ret && !coerceFast(fr.ret, d->ret)) return I.coerce(fr.ret, d->ret, f->closure, ("wynik " + d->name).c_str());
    return std::move(fr.ret);
}

} // namespace ax
