// Axiom — skompilowana postać modułu: binarny zapis drzewa składni (AST).
// Używana w bibliotekach .axc (axiom build --lib) i w programach wykonywalnych (axiom build).
// Moduł jest sprawdzony składniowo przy kompilacji; przy wczytaniu nie jest potrzebne źródło ani parser.
#include "interp.h"
#include "parser.h"
#include "tools.h"
#include <cmath>
#include <cstring>

namespace ax {

static const char kAstMagic[8] = {'\x7f', 'A', 'X', 'A', 'S', 'T', '4', '\n'};

bool isCompiledAst(const std::string& s) { return s.size() >= 8 && std::memcmp(s.data(), kAstMagic, 8) == 0; }

namespace {

// `names` zawiera identyfikatory nazw tylko w niektórych węzłach (w innych: operatory, liczniki, flagi)
bool namesAreIds(NK k) {
    return k == NK::Global || k == NK::Nonlocal || k == NK::For || k == NK::ImportFrom || k == NK::Tuple || k == NK::PClass;
}

struct Writer {
    std::string o;
    std::vector<std::string> names;
    std::unordered_map<int, uint64_t> nameIdx;

    void u(uint64_t v) { while (v >= 0x80) { o += (char)(v | 0x80); v >>= 7; } o += (char)v; }
    void i(int64_t v) { u(((uint64_t)v << 1) ^ (uint64_t)(v >> 63)); }
    void s(const std::string& x) { u(x.size()); o += x; }
    void f(double d) { char b[8]; std::memcpy(b, &d, 8); o.append(b, 8); }
    void name(int id) {
        if (id < 0) { u(0); return; }
        auto it = nameIdx.find(id);
        if (it == nameIdx.end()) { names.push_back(nameOf(id)); it = nameIdx.emplace(id, names.size()).first; }
        u(it->second);
    }
    void type(TypeNode* t) {
        if (!t) { u(0); return; }
        u(t->optional ? 2 : 1);
        s(t->name);
        u(t->args.size());
        for (auto* a : t->args) type(a);
        u(t->alts.size());
        for (auto* a : t->alts) type(a);
    }
    void nodes(const std::vector<Node*>& v) { u(v.size()); for (Node* n : v) node(n); }
    void node(Node* n) {
        if (!n) { u(0); return; }
        uint64_t fl = 1;
        if (n->a) fl |= 1u << 1;
        if (n->b) fl |= 1u << 2;
        if (n->c) fl |= 1u << 3;
        if (n->d) fl |= 1u << 4;
        if (!n->list.empty()) fl |= 1u << 5;
        if (!n->list2.empty()) fl |= 1u << 6;
        if (!n->names.empty()) fl |= 1u << 7;
        if (n->type) fl |= 1u << 8;
        if (n->fn) fl |= 1u << 9;
        if (n->cls) fl |= 1u << 10;
        if (n->flag) fl |= 1u << 11;
        if (n->flag2) fl |= 1u << 12;
        if (!n->s.empty()) fl |= 1u << 13;
        if (n->ival) fl |= 1u << 14;
        if (n->fval != 0 || std::signbit(n->fval)) fl |= 1u << 15;
        if (n->op) fl |= 1u << 16;
        if (n->name >= 0) fl |= 1u << 17;
        if (n->name2 >= 0) fl |= 1u << 18;
        u(fl);
        u((uint64_t)n->k);
        u((uint64_t)n->line);
        u((uint64_t)n->col);
        if (n->op) i(n->op);
        if (n->name >= 0) name(n->name);
        if (n->name2 >= 0) name(n->name2);
        if (n->ival) i(n->ival);
        if (fl & (1u << 15)) f(n->fval);
        if (!n->s.empty()) s(n->s);
        if (n->a) node(n->a);
        if (n->b) node(n->b);
        if (n->c) node(n->c);
        if (n->d) node(n->d);
        if (!n->list.empty()) nodes(n->list);
        if (!n->list2.empty()) nodes(n->list2);
        if (!n->names.empty()) {
            u(n->names.size());
            bool ids = namesAreIds(n->k);
            for (int x : n->names) { if (ids) name(x); else i(x); }
        }
        if (n->type) type(n->type);
        if (n->fn) func(n->fn);
        if (n->cls) cls(n->cls);
    }
    void func(FuncDecl* d) {
        s(d->name);
        name(d->nameId);
        u(d->params.size());
        for (auto& p : d->params) {
            name(p.name);
            type(p.type);
            node(p.deflt);
            u((uint64_t)p.kind | (p.kwOnly ? 4 : 0) | (p.posOnly ? 8 : 0) | ((uint64_t)p.mode << 4));
        }
        type(d->ret);
        node(d->body);
        u((d->exprBody ? 1 : 0) | (d->isAsync ? 2 : 0) | (d->hasYield ? 4 : 0) | (d->noBody ? 8 : 0) | (d->isExtern ? 16 : 0) |
          (d->isMethod ? 32 : 0) | (d->isCtor ? 64 : 0));
        s(d->externLib);
        u(d->needs);
        u((uint64_t)d->access);
        u(d->typeParams.size());
        for (int t : d->typeParams) name(t);
        u(d->typeConstraints.size());
        for (auto* t : d->typeConstraints) type(t);
        nodes(d->decorators);
        u(d->globals.size());
        for (int g : d->globals) name(g);
        u(d->nonlocals.size());
        for (int g : d->nonlocals) name(g);
        u((uint64_t)d->line);
        s(d->extendType);
    }
    void cls(ClassDecl* c) {
        s(c->name);
        name(c->nameId);
        u((uint64_t)c->kind);
        nodes(c->bases);
        node(c->body);
        nodes(c->decorators);
        u(c->variants.size());
        for (auto& v : c->variants) {
            name(v.name);
            u((uint64_t)v.arity);
            u(v.types.size());
            for (auto* t : v.types) type(t);
            node(v.value);
        }
        u(c->typeParams.size());
        for (int t : c->typeParams) name(t);
        u(c->typeConstraints.size());
        for (auto* t : c->typeConstraints) type(t);
        u((uint64_t)c->line);
    }
};

struct Reader {
    const std::string& d;
    size_t p;
    std::string file;
    std::vector<int> names;   // indeks lokalny -> identyfikator nazwy w tym procesie

    [[noreturn]] void bad() { throw SyntaxError("uszkodzony plik skompilowany (inna wersja Axiom?)", file, 0, 0); }
    uint64_t u() {
        uint64_t v = 0;
        int sh = 0;
        for (;;) {
            if (p >= d.size() || sh > 63) bad();
            unsigned char c = (unsigned char)d[p++];
            v |= (uint64_t)(c & 0x7f) << sh;
            if (!(c & 0x80)) return v;
            sh += 7;
        }
    }
    int64_t i() { uint64_t v = u(); return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }
    std::string s() {
        uint64_t n = u();
        if (n > d.size() - p) bad();
        std::string x = d.substr(p, (size_t)n);
        p += (size_t)n;
        return x;
    }
    double f() { if (d.size() - p < 8) bad(); double x; std::memcpy(&x, d.data() + p, 8); p += 8; return x; }
    size_t count() { uint64_t n = u(); if (n > d.size()) bad(); return (size_t)n; }
    int name() {
        uint64_t k = u();
        if (k == 0) return -1;
        if (k > names.size()) bad();
        return names[(size_t)k - 1];
    }
    TypeNode* type() {
        uint64_t k = u();
        if (k == 0) return nullptr;
        auto* t = new TypeNode();
        t->optional = k == 2;
        t->name = s();
        size_t n = count();
        for (size_t x = 0; x < n; x++) t->args.push_back(type());
        n = count();
        for (size_t x = 0; x < n; x++) t->alts.push_back(type());
        return t;
    }
    void nodes(std::vector<Node*>& v) { size_t n = count(); v.reserve(n); for (size_t x = 0; x < n; x++) v.push_back(node()); }
    Node* node() {
        uint64_t fl = u();
        if (fl == 0) return nullptr;
        uint64_t k = u();
        if (k > (uint64_t)NK::Last_) bad();
        int line = (int)u(), col = (int)u();
        Node* n = new Node((NK)k, line, col);
        if (fl & (1u << 16)) n->op = (int)i();
        if (fl & (1u << 17)) n->name = name();
        if (fl & (1u << 18)) n->name2 = name();
        if (fl & (1u << 14)) n->ival = i();
        if (fl & (1u << 15)) n->fval = f();
        if (fl & (1u << 13)) n->s = s();
        if (fl & (1u << 1)) n->a = node();
        if (fl & (1u << 2)) n->b = node();
        if (fl & (1u << 3)) n->c = node();
        if (fl & (1u << 4)) n->d = node();
        if (fl & (1u << 5)) nodes(n->list);
        if (fl & (1u << 6)) nodes(n->list2);
        if (fl & (1u << 7)) {
            size_t cnt = count();
            bool ids = namesAreIds(n->k);
            for (size_t x = 0; x < cnt; x++) n->names.push_back(ids ? name() : (int)i());
        }
        if (fl & (1u << 8)) n->type = type();
        if (fl & (1u << 9)) n->fn = func();
        if (fl & (1u << 10)) n->cls = cls();
        n->flag = (fl & (1u << 11)) != 0;
        n->flag2 = (fl & (1u << 12)) != 0;
        return n;
    }
    FuncDecl* func() {
        auto* d2 = new FuncDecl();
        d2->name = s();
        d2->nameId = name();
        size_t n = count();
        for (size_t x = 0; x < n; x++) {
            Param pr;
            pr.name = name();
            pr.type = type();
            pr.deflt = node();
            uint64_t k = u();
            pr.kind = (ParamKind)(k & 3);
            pr.kwOnly = (k & 4) != 0;
            pr.posOnly = (k & 8) != 0;
            pr.mode = (ParamMode)((k >> 4) & 3);
            d2->params.push_back(pr);
        }
        d2->ret = type();
        d2->body = node();
        uint64_t fl = u();
        d2->exprBody = fl & 1; d2->isAsync = fl & 2; d2->hasYield = fl & 4; d2->noBody = fl & 8;
        d2->isExtern = fl & 16; d2->isMethod = fl & 32; d2->isCtor = fl & 64;
        d2->externLib = s();
        d2->needs = (uint8_t)u();
        d2->access = (int)u();
        n = count();
        for (size_t x = 0; x < n; x++) d2->typeParams.push_back(name());
        n = count();
        for (size_t x = 0; x < n; x++) d2->typeConstraints.push_back(type());
        nodes(d2->decorators);
        n = count();
        for (size_t x = 0; x < n; x++) d2->globals.insert(name());
        n = count();
        for (size_t x = 0; x < n; x++) d2->nonlocals.insert(name());
        d2->line = (int)u();
        d2->extendType = s();
        return d2;
    }
    ClassDecl* cls() {
        auto* c = new ClassDecl();
        c->name = s();
        c->nameId = name();
        c->kind = (ClassKind)u();
        nodes(c->bases);
        c->body = node();
        nodes(c->decorators);
        size_t n = count();
        for (size_t x = 0; x < n; x++) {
            VariantDecl v;
            v.name = name();
            v.arity = (int)u();
            size_t tn = count();
            for (size_t y = 0; y < tn; y++) v.types.push_back(type());
            v.value = node();
            c->variants.push_back(v);
        }
        n = count();
        for (size_t x = 0; x < n; x++) c->typeParams.push_back(name());
        n = count();
        for (size_t x = 0; x < n; x++) c->typeConstraints.push_back(type());
        c->line = (int)u();
        return c;
    }
};

}   // namespace

std::string serializeAst(Node* prog) {
    Writer w;
    w.node(prog);
    Writer head;
    head.u(w.names.size());
    for (auto& n : w.names) head.s(n);
    return std::string(kAstMagic, 8) + head.o + w.o;
}

Node* deserializeAst(const std::string& blob, const std::string& file) {
    Reader r{blob, 8, file, {}};
    if (!isCompiledAst(blob)) r.bad();
    size_t n = r.count();
    r.names.reserve(n);
    for (size_t i = 0; i < n; i++) r.names.push_back(intern(r.s()));
    Node* prog = r.node();
    if (!prog || r.p != blob.size()) r.bad();
    return prog;
}

// Źródło (tekst) albo postać skompilowana -> drzewo składni.
Node* loadProgram(const std::string& src, const std::string& file, bool lenientEnd) {
    if (isCompiledAst(src)) return deserializeAst(src, file);
    return parseSource(src, file, lenientEnd);
}

} // namespace ax
