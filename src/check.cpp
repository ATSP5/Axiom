// Axiom — kontrola przed uruchomieniem. Działa na drzewie składni każdego modułu, zanim wykona się jego pierwsza
// instrukcja (axiom plik.ax, axiom test, axiom build, axiom check, serwer LSP). Każde znalezisko to błąd.
//
//   GPU        @cuda / @device: czy funkcja w ogóle może być kernelem (typy parametrów, brak wyniku, zwykła funkcja).
//   zależności funkcja, która sięga do sieci, bazy, plików, procesów, środowiska albo bibliotek natywnych — wprost
//              lub przez inną funkcję — deklaruje to klauzulą `needs`. Liczy się samo użycie nazwy funkcji (także jako
//              wartości), dlatego funkcja przyjmująca funkcję w parametrze nie musi niczego deklarować.
//   własność   jeden zapisujący albo wielu czytających: zwykły parametr tylko czyta obiekt wywołującego, `mut` go
//              zmienia, `move` przejmuje. Zmienna oddana przez `move` (oraz pamięć po ffi.free i plik po close)
//              jest niedostępna do ponownego przypisania. Kolekcji nie wolno zmieniać w pętli, która po niej idzie.
//
// Analiza jest lokalna dla funkcji i nie śledzi wartości o nieznanym typie: metody takich obiektów z klauzulą `needs`
// sprawdza jeszcze interpreter (Interp::checkNeeds). Obiekty ukryte w polach i kolekcjach śledzi analiza wskazań (Obj):
// każda zmienna ma zbiór obiektów, na które może wskazywać, a funkcje wołane po drodze mają streszczenia (Summary).
// Pomija ona to, czego nie umie ustalić (nieznane metody, wynik funkcji natywnych), więc nie zgłasza fałszywych błędów.
#include "check.h"
#include "interp.h"
#include "lexer.h"
#include "parser.h"
#include "tools.h"
#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <set>

namespace ax {

ModuleFinder g_findModule;

// ======================================================================= nazwy zależności
static const std::pair<const char*, uint8_t> kNeeds[] = {
    {"net", NEED_NET}, {"db", NEED_DB}, {"fs", NEED_FS}, {"proc", NEED_PROC}, {"env", NEED_ENV}, {"ffi", NEED_FFI}};

uint8_t needByName(const std::string& s) {
    for (auto& n : kNeeds) if (s == n.first) return n.second;
    return 0;
}
std::string needNames(uint8_t mask) {
    std::string o;
    for (auto& n : kNeeds) if (mask & n.second) o += (o.empty() ? "" : ", ") + std::string(n.first);
    return o;
}

uint8_t nativeNeeds(const std::string& mod, const std::string& name) {
    using Set = std::set<std::string>;
    if (mod == "socket" || mod == "http" || mod == "urllib" || mod == "requests") {
        static const Set pure = {"AF_INET", "SOCK_STREAM", "SOCK_DGRAM", "parse_qs", "quote", "unquote", "urlencode"};
        return pure.count(name) ? 0 : NEED_NET;
    }
    if (mod == "sqlite3") return name == "connect" || name == "Connection" ? NEED_DB : 0;
    if (mod == "os") {
        static const Set fs = {"chdir", "exists", "getcwd", "listdir", "makedirs", "mkdir", "remove", "rename", "rmdir", "stat", "unlink", "walk"};
        static const Set env = {"environ", "getenv", "putenv"};
        return fs.count(name) ? NEED_FS : env.count(name) ? NEED_ENV : name == "system" ? NEED_PROC : 0;
    }
    if (mod == "os.path") {
        static const Set fs = {"exists", "getmtime", "getsize", "isdir", "isfile", "islink", "realpath"};
        return fs.count(name) ? NEED_FS : name == "expanduser" ? NEED_ENV : 0;
    }
    if (mod == "shutil") return NEED_FS;
    if (mod == "glob") return name == "glob" ? NEED_FS : 0;
    if (mod == "subprocess") return NEED_PROC;
    if (mod == "ffi") return NEED_FFI;
    if (mod == "gzip") return name == "open" ? NEED_FS : 0;
    if (mod == "zipfile") return name == "ZipFile" || name == "is_zipfile" ? NEED_FS : 0;
    if (mod == "wykres" || mod == "pyplot") return name == "savefig" || name == "show" ? NEED_FS : 0;
    return 0;
}

static uint8_t builtinNeeds(const std::string& name) {
    return name == "open" || name == "load_npy" || name == "save_npy" ? NEED_FS : 0;
}

namespace {

// ======================================================================= tablice modułów
struct Mod;
struct Import { std::string module; int level = 0; int name = -1; bool cLib = false; };   // name >= 0: from module import name
struct ClassRef { ClassDecl* c = nullptr; Mod* m = nullptr; explicit operator bool() const { return c != nullptr; } };

struct Mod {
    std::string file;
    std::map<int, std::vector<FuncDecl*>> funcs;
    std::map<int, ClassDecl*> classes;
    std::map<int, Import> imports;
    std::vector<Import> stars;
    std::map<int, Node*> aliases;          // otworz = open; usun = os.remove
    std::set<int> vars;                    // inne nazwy przypisywane na poziomie modułu
    std::map<int, std::vector<Mod*>> memo; // wczytane moduły Axiom (nullptr = natywny / nieznany)
};

std::map<std::string, std::unique_ptr<Mod>>& modCache() { static std::map<std::string, std::unique_ptr<Mod>> c; return c; }

void targetNames(Node* t, const std::function<void(Node*)>& f) {
    if (!t) return;
    if (t->k == NK::Name) f(t);
    else if (t->k == NK::Tuple || t->k == NK::List) for (Node* x : t->list) targetNames(x, f);
    else if (t->k == NK::Starred) targetNames(t->a, f);
}
void patternNames(Node* p, const std::function<void(int)>& f) {
    if (!p) return;
    if ((p->k == NK::PCapture || p->k == NK::PAs || p->k == NK::PStar) && p->name >= 0) f(p->name);
    if (p->k == NK::PAs) patternNames(p->a, f);
    for (Node* x : p->list) patternNames(x, f);
    for (Node* x : p->list2) patternNames(x, f);
}

int importAlias(Node* n) {      // nazwa wprowadzana przez `import a.b [as x]`
    if (n->name >= 0) return n->name;
    return intern(n->s.substr(0, n->s.find('.')));
}

// deklaracje widoczne na poziomie modułu (także w if / try / with, bo tam nie powstaje osobna funkcja)
void collectDecls(Node* s, Mod& m) {
    if (!s) return;
    switch (s->k) {
        case NK::FuncDef: if (s->fn->extendType.empty()) m.funcs[s->fn->nameId].push_back(s->fn); return;
        case NK::ClassDef: m.classes[s->cls->nameId] = s->cls; return;
        case NK::Import: {
            Import im;
            im.module = s->s;
            im.cLib = s->flag;
            if (s->name < 0 && s->s.find('.') != std::string::npos && !s->flag) im.module = s->s.substr(0, s->s.find('.'));
            m.imports[importAlias(s)] = im;
            return;
        }
        case NK::ImportFrom:
            if (s->flag) { m.stars.push_back({s->s, (int)s->ival, -1}); return; }
            for (size_t i = 0; i + 1 < s->names.size(); i += 2) m.imports[s->names[i + 1]] = {s->s, (int)s->ival, s->names[i]};
            return;
        case NK::Assign:
            for (Node* t : s->list) targetNames(t, [&](Node* n) { m.vars.insert(n->name); });
            if (s->a && (s->a->k == NK::Name || s->a->k == NK::Attr))
                for (Node* t : s->list) if (t->k == NK::Name) m.aliases[t->name] = s->a;
            return;
        case NK::Decl: m.vars.insert(s->name); return;
        case NK::For: targetNames(s->a, [&](Node* n) { m.vars.insert(n->name); }); collectDecls(s->c, m); collectDecls(s->d, m); return;
        case NK::Block: case NK::If: case NK::While: case NK::Try: case NK::Except: case NK::With: case NK::Match: case NK::Case:
            for (Node* x : {s->a, s->b, s->c, s->d}) collectDecls(x, m);
            for (Node* x : s->list) collectDecls(x, m);
            for (Node* x : s->list2) collectDecls(x, m);
            return;
        case NK::WithItem: targetNames(s->b, [&](Node* n) { m.vars.insert(n->name); }); return;
        default: return;
    }
}

Mod* loadMod(const std::string& dotted, int level, const std::string& from) {
    static std::set<std::string> loading;
    if (!g_findModule) return nullptr;
    std::string path, src;
    if (!g_findModule(dotted, level, from, path, src)) return nullptr;
    auto it = modCache().find(path);
    if (it != modCache().end()) return it->second.get();
    if (!loading.insert(path).second) return nullptr;
    Mod* res = nullptr;
    try {
        Node* prog = loadProgram(src, path);
        auto m = std::make_unique<Mod>();
        m->file = path;
        collectDecls(prog, *m);
        res = m.get();
        modCache()[path] = std::move(m);
    } catch (SyntaxError&) {}              // zgłosi go dopiero import tego modułu
    loading.erase(path);
    return res;
}

bool isNativeModule(const std::string& name) {
    static const std::set<std::string> s = {
        "os", "os.path", "sys", "shutil", "glob", "subprocess", "socket", "http", "urllib", "requests", "sqlite3", "ffi", "time", "random",
        "json", "csv", "pickle", "zipfile", "gzip", "wykres", "pyplot", "zadania", "tasks", "asyncio", "zlib", "serializacja", "reflect",
        "tomllib", "toml", "xml", "struct", "fnmatch", "hashlib", "secrets", "uuid", "math", "re", "datetime", "itertools", "functools",
        "statistics", "base64", "copy", "hmac", "zoneinfo"};
    return s.count(name) != 0;
}

struct Sym {
    enum K { None, Var, Funcs, Class, Native, Module, NativeFn } k = None;
    const std::vector<FuncDecl*>* fns = nullptr;
    ClassRef cls;
    Mod* mod = nullptr;        // Module; Funcs: moduł, w którym są zdefiniowane
    std::string native;        // Native: nazwa modułu
    uint8_t needs = 0;         // NativeFn
};

Sym lookupMod(Mod* m, int name, int depth = 0);
Sym moduleAttr(const Sym& m, int name);

Sym fromImport(Mod* m, const Import& im, int depth) {
    Sym s;
    if (depth > 8) return s;
    if (im.cLib) { s.k = Sym::Native; s.native = "ffi"; return s; }
    if (im.level == 0 && isNativeModule(im.module)) {
        if (im.name < 0) { s.k = Sym::Native; s.native = im.module; return s; }
        if (isNativeModule(im.module + "." + nameOf(im.name))) { s.k = Sym::Native; s.native = im.module + "." + nameOf(im.name); return s; }
        s.k = Sym::NativeFn;
        s.needs = nativeNeeds(im.module, nameOf(im.name));
        return s;
    }
    Mod* t = loadMod(im.module, im.level, m->file);
    if (im.name < 0) { if (t) { s.k = Sym::Module; s.mod = t; } else s.k = Sym::Var; return s; }
    if (t) {
        Sym r = lookupMod(t, im.name, depth + 1);
        if (r.k != Sym::None) return r;
    }
    Mod* sub = loadMod(im.module.empty() ? nameOf(im.name) : im.module + "." + nameOf(im.name), im.level, m->file);
    if (sub) { s.k = Sym::Module; s.mod = sub; return s; }
    s.k = Sym::Var;
    return s;
}

Sym lookupMod(Mod* m, int name, int depth) {
    Sym s;
    auto f = m->funcs.find(name);
    if (f != m->funcs.end()) { s.k = Sym::Funcs; s.fns = &f->second; s.mod = m; return s; }
    auto c = m->classes.find(name);
    if (c != m->classes.end()) { s.k = Sym::Class; s.cls = {c->second, m}; return s; }
    auto i = m->imports.find(name);
    if (i != m->imports.end()) return fromImport(m, i->second, depth);
    if (m->vars.count(name)) {
        auto al = m->aliases.find(name);
        if (al != m->aliases.end() && depth < 8) {
            Node* v = al->second;
            Sym r;
            if (v->k == NK::Name && v->name != name) {
                r = lookupMod(m, v->name, depth + 1);
                if (r.k == Sym::None && (r.needs = builtinNeeds(nameOf(v->name)))) r.k = Sym::NativeFn;
            } else if (v->k == NK::Attr && v->a->k == NK::Name) {
                Sym b = lookupMod(m, v->a->name, depth + 1);
                if (b.k == Sym::Module || b.k == Sym::Native) r = moduleAttr(b, v->name);
            }
            if (r.k == Sym::Funcs || r.k == Sym::Class || (r.k == Sym::NativeFn && r.needs)) return r;
        }
        s.k = Sym::Var;
        return s;
    }
    for (auto& st : m->stars) {
        Import im = st;
        im.name = name;
        if (im.level == 0 && isNativeModule(im.module)) {
            s.needs = nativeNeeds(im.module, nameOf(name));
            if (s.needs) { s.k = Sym::NativeFn; return s; }
            continue;
        }
        if (depth > 8) continue;
        if (Mod* t = loadMod(im.module, im.level, m->file)) {
            Sym r = lookupMod(t, name, depth + 1);
            if (r.k != Sym::None) return r;
        }
    }
    return s;
}

Sym moduleAttr(const Sym& m, int name) {
    Sym s;
    if (m.k == Sym::Module) return lookupMod(m.mod, name);
    std::string n = nameOf(name);
    if (isNativeModule(m.native + "." + n)) { s.k = Sym::Native; s.native = m.native + "." + n; return s; }
    s.k = Sym::NativeFn;
    s.needs = nativeNeeds(m.native, n);
    return s;
}

// ======================================================================= klasy
std::vector<ClassRef> linear(ClassRef c) {
    std::vector<ClassRef> out;
    std::set<ClassDecl*> seen;
    std::function<void(ClassRef)> go = [&](ClassRef r) {
        if (!r || !seen.insert(r.c).second) return;
        out.push_back(r);
        for (Node* b : r.c->bases) {
            Node* e = b && b->k == NK::ArgPos ? b->a : b;
            if (e && e->k == NK::GenericInst) e = e->a;
            Sym s;
            if (e && e->k == NK::Name) s = lookupMod(r.m, e->name);
            else if (e && e->k == NK::Attr && e->a->k == NK::Name) { Sym m = lookupMod(r.m, e->a->name); if (m.k == Sym::Module) s = lookupMod(m.mod, e->name); }
            if (s.k == Sym::Class) go(s.cls);
        }
    };
    go(c);
    return out;
}

std::vector<FuncDecl*> methodsOf(ClassRef c, int name) {
    for (auto& r : linear(c)) {
        std::vector<FuncDecl*> v;
        if (r.c->body) for (Node* s : r.c->body->list) if (s && s->k == NK::FuncDef && s->fn->nameId == name) v.push_back(s->fn);
        if (!v.empty()) return v;
    }
    return {};
}
Node* propertyOf(ClassRef c, int name) {
    for (auto& r : linear(c))
        if (r.c->body) for (Node* s : r.c->body->list) if (s && s->k == NK::PropDef && s->name == name) return s;
    return nullptr;
}
bool fieldOf(ClassRef c, int name) {
    for (auto& r : linear(c))
        if (r.c->body) for (Node* s : r.c->body->list) if (s && (s->k == NK::Decl || s->k == NK::PropDef) && s->name == name) return true;
    return false;
}

int thisName() { static const int n = intern("this"); return n; }

// a.b[i].c -> a (nullptr: nie zaczyna się od zmiennej)
Node* rootOf(Node* e) {
    while (e && (e->k == NK::Attr || e->k == NK::Index)) e = e->a;
    return e && e->k == NK::Name ? e : nullptr;
}
// "xs", "this.pozycje"; "" gdy to nie jest sama zmienna z polami
std::string pathOf(Node* e) {
    if (!e) return "";
    if (e->k == NK::Name) return nameOf(e->name);
    if (e->k == NK::Attr) { std::string p = pathOf(e->a); return p.empty() ? "" : p + "." + nameOf(e->name); }
    return "";
}
// obszar, do którego sięga wyrażenie (indeks = cała kolekcja)
std::string regionOf(Node* e) {
    while (e && e->k == NK::Index) e = e->a;
    if (e && e->k == NK::Attr) { std::string p = regionOf(e->a); return p.empty() ? "" : p + "." + nameOf(e->name); }
    return e && e->k == NK::Name ? nameOf(e->name) : "";
}
bool overlap(const std::string& a, const std::string& b) {
    const std::string &s = a.size() <= b.size() ? a : b, &l = a.size() <= b.size() ? b : a;
    return !s.empty() && l.compare(0, s.size(), s) == 0 && (l.size() == s.size() || l[s.size()] == '.');
}

bool isMutator(const std::string& n) {      // metody list, słowników i zbiorów, które zmieniają obiekt
    static const std::set<std::string> s = {"append", "fill", "extend", "insert", "pop", "popitem", "remove", "clear", "sort", "reverse", "add",
                                            "discard", "update", "setdefault"};
    return s.count(n) != 0;
}
bool valueType(TypeNode* t) {               // wartości niezmienne: przekazanie na własność niczego nie zabiera
    static const std::set<std::string> s = {"int", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "usize", "f16", "f32", "f64",
                                            "float", "bool", "str", "string", "bytes", "complex", "none"};
    return t && t->alts.empty() && s.count(t->name) != 0;
}
bool containerType(TypeNode* t) {
    static const std::set<std::string> s = {"list", "List", "dict", "Dict", "set", "Set"};
    return t && s.count(t->name) != 0;
}

void assignedIn(Node* n, std::map<int, int>& count, std::map<int, std::vector<FuncDecl*>>& fns, std::map<int, Import>& imps);
void namesIn(Node* n, std::map<int, Node*>& out, bool fromModule = false);
// nazwy użyte w funkcji, które nie są jej własne: bez parametrów, a patrząc z modułu także bez zmiennych lokalnych
// (w funkcji zagnieżdżonej przypisanie zmienia zmienną funkcji zewnętrznej, więc tam zostają)
void freeNames(FuncDecl* f, std::map<int, Node*>& out, bool fromModule) {
    std::map<int, Node*> in;
    namesIn(f->body, in, fromModule);
    for (auto& p : f->params) in.erase(p.name);
    if (fromModule) {
        std::map<int, int> own;
        std::map<int, std::vector<FuncDecl*>> fns;
        std::map<int, Import> imps;
        assignedIn(f->body, own, fns, imps);
        for (auto& o : own) if (!f->globals.count(o.first) && !f->nonlocals.count(o.first)) in.erase(o.first);
    }
    out.insert(in.begin(), in.end());
    for (auto& p : f->params) namesIn(p.deflt, out, fromModule);
}
// wszystkie nazwy użyte w kodzie razem z funkcjami zagnieżdżonymi (do wykrywania zmiennych przechwyconych)
void namesIn(Node* n, std::map<int, Node*>& out, bool fromModule) {
    if (!n) return;
    if (n->k == NK::Name) out.emplace(n->name, n);
    for (Node* x : {n->a, n->b, n->c, n->d}) namesIn(x, out, fromModule);
    for (Node* x : n->list) namesIn(x, out, fromModule);
    for (Node* x : n->list2) namesIn(x, out, fromModule);
    if (n->fn) freeNames(n->fn, out, fromModule);
    if (n->cls) namesIn(n->cls->body, out, fromModule);
}
// nazwy przypisywane wprost w ciele funkcji (bez funkcji zagnieżdżonych)
void assignedIn(Node* n, std::map<int, int>& count, std::map<int, std::vector<FuncDecl*>>& fns, std::map<int, Import>& imps) {
    if (!n) return;
    auto add = [&](int nm) { count[nm]++; };
    switch (n->k) {
        case NK::FuncDef: fns[n->fn->nameId].push_back(n->fn); return;
        case NK::ClassDef: add(n->cls->nameId); return;
        case NK::Lambda: return;
        case NK::Assign: for (Node* t : n->list) targetNames(t, [&](Node* x) { add(x->name); }); break;
        case NK::Decl: add(n->name); break;
        case NK::AugAssign: targetNames(n->a, [&](Node* x) { add(x->name); }); break;
        case NK::For: case NK::CompFor: targetNames(n->a, [&](Node* x) { add(x->name); }); break;
        case NK::WithItem: targetNames(n->b, [&](Node* x) { add(x->name); }); break;
        case NK::Walrus: case NK::Except: case NK::QFrom: case NK::QLet: case NK::QJoin: if (n->name >= 0) add(n->name); break;
        case NK::Case: patternNames(n->a, add); break;
        case NK::Import: { Mod tmp; collectDecls(n, tmp); for (auto& p : tmp.imports) imps[p.first] = p.second; return; }
        case NK::ImportFrom: { Mod tmp; collectDecls(n, tmp); for (auto& p : tmp.imports) imps[p.first] = p.second; return; }
        default: break;
    }
    if (n->name2 >= 0 && (n->k == NK::QSelect || n->k == NK::QGroup || n->k == NK::QJoin)) add(n->name2);
    for (Node* x : {n->a, n->b, n->c, n->d}) assignedIn(x, count, fns, imps);
    for (Node* x : n->list) assignedIn(x, count, fns, imps);
    for (Node* x : n->list2) assignedIn(x, count, fns, imps);
}

// ======================================================================= czy metoda zmienia `this`
struct Mutation {
    std::map<FuncDecl*, int> memo;        // 1 = zmienia, 0 = nie (także w trakcie liczenia: rekurencja)
    bool method(ClassRef c, int name) {
        for (FuncDecl* f : methodsOf(c, name)) if (decl(c, f)) return true;
        return false;
    }
    bool decl(ClassRef c, FuncDecl* f) {
        if (!f->isMethod) return false;
        auto it = memo.find(f);
        if (it != memo.end()) return it->second != 0;
        memo[f] = 0;
        std::map<int, int> cnt;
        std::map<int, std::vector<FuncDecl*>> fns;
        std::map<int, Import> imps;
        assignedIn(f->body, cnt, fns, imps);
        std::set<int> locals;
        for (auto& p : f->params) if (p.name != thisName()) locals.insert(p.name);
        for (auto& p : cnt) if (!fieldOf(c, p.first)) locals.insert(p.first);
        bool r = walk(c, f->body, locals);
        memo[f] = r;
        return r;
    }
    bool own(ClassRef c, Node* root, const std::set<int>& locals) {     // this... albo pole klasy bez this
        return root && (root->name == thisName() || (!locals.count(root->name) && fieldOf(c, root->name)));
    }
    bool writes(ClassRef c, Node* t, const std::set<int>& locals) {
        if (!t) return false;
        if (t->k == NK::Tuple || t->k == NK::List) { for (Node* x : t->list) if (writes(c, x, locals)) return true; return false; }
        if (t->k == NK::Name) return !locals.count(t->name) && fieldOf(c, t->name);
        return (t->k == NK::Attr || t->k == NK::Index) && own(c, rootOf(t), locals);
    }
    bool walk(ClassRef c, Node* n, const std::set<int>& locals) {
        if (!n) return false;
        if (n->k == NK::Assign) for (Node* t : n->list) if (writes(c, t, locals)) return true;
        if (n->k == NK::AugAssign && writes(c, n->a, locals)) return true;
        if (n->k == NK::Call && n->a && n->a->k == NK::Attr) {
            Node* recv = n->a->a;
            if (recv->k == NK::Name && recv->name == thisName()) { if (method(c, n->a->name)) return true; }
            else if (own(c, rootOf(recv), locals) && isMutator(nameOf(n->a->name))) return true;
        }
        for (Node* x : {n->a, n->b, n->c, n->d}) if (walk(c, x, locals)) return true;
        for (Node* x : n->list) if (walk(c, x, locals)) return true;
        for (Node* x : n->list2) if (walk(c, x, locals)) return true;
        return n->fn && walk(c, n->fn->body, locals);
    }
};

// ======================================================================= analiza funkcji
enum class Gone : uint8_t { Moved, Freed, Closed };
struct GoneAt { Gone why; int line; };

// Obiekt, na który może wskazywać zmienna. base: parametr (Param*) albo miejsce utworzenia (Node*). Obiekt pochodzący
// z parametru pamięta drogę od niego: xs, xs[...], cfg.lista (ELEM = element kolekcji).
constexpr int ELEM = -1;
struct Obj {
    const void* base = nullptr;
    std::vector<int> path;
    auto operator<=>(const Obj&) const = default;
};
using Pts = std::set<Obj>;
using Heap = std::map<std::pair<Obj, int>, Pts>;      // (obiekt, pole albo ELEM) -> co tam zapisano

// Co funkcja robi z obiektami dostępnymi przez parametry; pozwala śledzić je przez wywołania.
struct Summary {
    std::set<Obj> writes;              // zmieniane obiekty pochodzące z parametrów
    Pts ret;
    Heap heap;
    bool ready = false;
};

struct State {
    std::map<int, Pts> vars;
    Heap heap;
    std::map<Obj, int> goneObj;        // obiekty oddane przez move -> linia
    std::map<int, GoneAt> gone;        // oddane / zwolnione (na którejś ścieżce), zamknięte (na każdej)
    std::set<int> owned;               // parametry, pod które podstawiono własną wartość
    std::map<int, Gone> res;           // zasoby: Freed = pamięć z ffi.alloc, Closed = plik / gniazdo / baza
    bool dead = false;
};

void merge(State& a, const State& b) {
    if (b.dead) return;
    if (a.dead) { a = b; return; }
    for (auto it = a.gone.begin(); it != a.gone.end();)
        if (it->second.why == Gone::Closed && !b.gone.count(it->first)) it = a.gone.erase(it); else ++it;
    for (auto& g : b.gone) if (g.second.why != Gone::Closed) a.gone.emplace(g);
    for (auto it = a.owned.begin(); it != a.owned.end();) if (!b.owned.count(*it)) it = a.owned.erase(it); else ++it;
    for (auto& r : b.res) a.res.emplace(r);
    for (auto& v : b.vars) a.vars[v.first].insert(v.second.begin(), v.second.end());
    for (auto& h : b.heap) {
        auto it = a.heap.find(h.first);
        if (it == a.heap.end()) a.heap.insert(h);
        else it->second.insert(h.second.begin(), h.second.end());
    }
    a.goneObj.insert(b.goneObj.begin(), b.goneObj.end());
}

struct Checker {
    Mod* mod;
    const CheckOptions& opt;
    std::vector<CheckIssue> out;
    std::set<std::string> seen;
    Mutation mutation;
    std::set<int> methodNames;             // metody klas tego modułu: odróżniają własne `add` od metody zbioru

    // wspólne dla kontroli i cichych przebiegów liczących streszczenia
    struct Shared {
        std::map<const FuncDecl*, Summary> sums;
        std::map<std::pair<const void*, const void*>, std::unique_ptr<char>> synth;   // obiekt utworzony w wywołanej funkcji
        std::set<const void*> inLoop;                                                 // miejsca, które tworzą wiele obiektów
    };
    std::shared_ptr<Shared> sh = std::make_shared<Shared>();
    bool silent = false;
    const Summary& summary(FuncDecl* f, Mod* m, ClassRef c);

    void issue(CheckKind k, Node* at, const std::string& msg, FuncDecl* fn = nullptr, uint8_t needs = 0, Param* p = nullptr) {
        if (silent || !seen.insert(std::to_string((int)k) + ":" + std::to_string(at->line) + ":" + std::to_string(at->col) + ":" + msg).second) return;
        out.push_back({k, at->line, at->col, msg, fn, needs, p});
    }
};

struct Scope {
    Checker& ck;
    Scope* up;
    FuncDecl* fn;                          // nullptr: poziom modułu (albo ciało klasy)
    bool lambda;
    ClassRef cls;                          // klasa, w której jest metoda
    std::map<int, int> assigned;
    std::map<int, std::vector<FuncDecl*>> nested;
    std::map<int, Import> imports;
    std::map<int, Node*> captured;         // nazwy użyte w funkcjach zagnieżdżonych
    std::map<int, Node*> aliases;          // y = x (jedyne przypisanie y)
    std::map<int, TypeNode*> declared;
    std::map<int, Node*> created;          // x = Klasa(...) (jedyne przypisanie x)
    std::map<int, Node*> allocs;           // x = ffi.alloc(...)
    std::set<int> released;                // zwolnione, zwrócone, zapisane gdzieś dalej
    struct Loop { std::string path; Node* at; Pts objs; };
    std::vector<Loop> loops;
    int exitDepth = 1 << 30;               // od której pętli wychodzi się zaraz po bieżącej instrukcji
    std::vector<State*> tryStates;
    const State* outer = nullptr;          // stan funkcji zewnętrznej w miejscu definicji
    Summary* sum = nullptr;
    std::map<Node*, Pts> compValue;        // elementy listy składanej

    Scope(Checker& c, Scope* u, FuncDecl* f, bool lam, ClassRef cr) : ck(c), up(u), fn(f), lambda(lam), cls(cr) {}

    // ---- nazwy
    Param* param(int name) const {
        if (fn) for (auto& p : fn->params) if (p.name == name) return &p;
        return nullptr;
    }
    bool local(int name) const {
        if (fn && (fn->globals.count(name) || fn->nonlocals.count(name))) return false;
        if (param(name)) return true;
        if (!assigned.count(name)) return false;
        for (Scope* s = up; s; s = s->up) if (s->fn && (s->param(name) || s->assigned.count(name))) return false;   // przypisanie zmienia zmienną z zewnątrz
        return !(cls && fieldOf(cls, name));
    }
    Scope* owner(int name) { for (Scope* s = this; s; s = s->up) if (s->local(name)) return s; return nullptr; }
    Sym resolve(int name) {
        Sym s;
        for (Scope* x = this; x; x = x->up) {
            if (!x->fn) break;
            if (x->local(name)) { s.k = Sym::Var; return s; }
            auto f = x->nested.find(name);
            if (f != x->nested.end()) { s.k = Sym::Funcs; s.fns = &f->second; return s; }
            auto i = x->imports.find(name);
            if (i != x->imports.end()) return fromImport(ck.mod, i->second, 0);
        }
        if (cls && fieldOf(cls, name)) { s.k = Sym::Var; return s; }
        s = lookupMod(ck.mod, name);
        if (s.k != Sym::None) return s;
        if (ck.opt.outer) if (const FuncDecl* d = ck.opt.outer(name)) {
            static std::map<const FuncDecl*, std::vector<FuncDecl*>> keep;
            auto& v = keep[d];
            if (v.empty()) v.push_back(const_cast<FuncDecl*>(d));
            s.k = Sym::Funcs; s.fns = &v;
            return s;
        }
        s.needs = builtinNeeds(nameOf(name));
        if (s.needs) s.k = Sym::NativeFn;
        return s;
    }
    Sym symOf(Node* e) {        // nazwa albo moduł.nazwa
        if (!e) return {};
        if (e->k == NK::GenericInst) return symOf(e->a);
        if (e->k == NK::Name) return resolve(e->name);
        if (e->k == NK::Attr) {
            Sym s = symOf(e->a);
            if (s.k == Sym::Module || s.k == Sym::Native) return moduleAttr(s, e->name);
        }
        return {};
    }
    ClassRef classOfType(TypeNode* t) {
        if (!t || !t->alts.empty() || t->name.empty()) return {};
        size_t d = t->name.find('.');
        Sym s = lookupMod(ck.mod, intern(t->name.substr(0, d)));
        if (d != std::string::npos && s.k == Sym::Module) s = lookupMod(s.mod, intern(t->name.substr(d + 1)));
        return s.k == Sym::Class ? s.cls : ClassRef{};
    }
    TypeNode* typeOf(int name) {
        Scope* o = owner(name);
        if (!o) return nullptr;
        if (Param* p = o->param(name)) return p->type;
        auto it = o->declared.find(name);
        return it == o->declared.end() ? nullptr : it->second;
    }
    ClassRef classOf(Node* e) {
        if (!e) return {};
        if (e->k == NK::Call) { Sym s = symOf(e->a); return s.k == Sym::Class ? s.cls : ClassRef{}; }
        if (e->k == NK::Move) e = e->a;
        if (e->k != NK::Name) return {};
        if (e->name == thisName()) return cls;
        if (ClassRef c = classOfType(typeOf(e->name))) return c;
        Scope* o = owner(e->name);
        if (!o) { for (o = this; o->up; o = o->up) {} }       // zmienna modułu
        auto it = o->created.find(e->name);
        return it == o->created.end() ? ClassRef{} : o->classOf(it->second);
    }

    // ---- zależności
    FuncDecl* declaring() { for (Scope* s = this; s; s = s->up) if (s->fn && !s->lambda) return s->fn; return nullptr; }
    void need(Node* at, uint8_t mask, const std::string& what) {
        if (!mask) return;
        FuncDecl* d = declaring();
        uint8_t have = d ? d->needs : ck.opt.topNeeds, miss = mask & ~have;
        if (!miss) return;
        std::string who = !d ? std::string("kod w exec()") : d->isCtor ? "konstruktor '" + (cls ? cls.c->name : std::string("con")) + "'" : "funkcja '" + d->name + "'";
        ck.issue(CheckKind::Needs, at, who + " używa '" + what + "', więc musi to deklarować — dopisz: needs " + needNames(miss), d, miss);
    }
    static uint8_t needsOf(const std::vector<FuncDecl*>& v) {
        uint8_t m = 0;
        for (FuncDecl* f : v) { m |= f->needs == NEED_ALL ? 0 : f->needs; if (f->isExtern) m |= NEED_FFI; }
        return m;
    }
    static std::string show(Node* e) {
        if (e->k == NK::Name) return nameOf(e->name);
        if (e->k == NK::Attr) { std::string p = show(e->a); return (p.empty() ? "" : p + ".") + nameOf(e->name); }
        if (e->k == NK::GenericInst) return show(e->a);
        return "";
    }
    void mention(Node* e, const Sym& s) {      // samo użycie nazwy funkcji lub klasy
        if (s.k == Sym::Funcs) need(e, needsOf(*s.fns), show(e));
        else if (s.k == Sym::NativeFn) need(e, s.needs, show(e));
        else if (s.k == Sym::Class) need(e, needsOf(methodsOf(s.cls, intern("__init__"))), show(e));
    }

    // ---- własność
    void useVar(Node* e, State& st) {
        auto g = st.gone.find(e->name);
        if (st.dead) return;
        if (g == st.gone.end()) {
            auto v = st.vars.find(e->name);
            if (st.goneObj.empty() || v == st.vars.end() || v->second.size() != 1) return;
            auto o = st.goneObj.find(*v->second.begin());
            if (o != st.goneObj.end())
                ck.issue(CheckKind::Ownership, e, "zmienna '" + nameOf(e->name) + "' wskazuje ten sam obiekt, który został oddany (move) w linii " + std::to_string(o->second));
            return;
        }
        std::string n = "'" + nameOf(e->name) + "'", ln = std::to_string(g->second.line);
        if (g->second.why == Gone::Moved)
            ck.issue(CheckKind::Ownership, e, "zmienna " + n + " została oddana (move) w linii " + ln + " — przypisz jej nową wartość albo przekaż kopię: copy.deepcopy(" + nameOf(e->name) + ")");
        else if (g->second.why == Gone::Freed)
            ck.issue(CheckKind::Ownership, e, "pamięć " + n + " została zwolniona (ffi.free) w linii " + ln);
        else
            ck.issue(CheckKind::Ownership, e, "zasób " + n + " został zamknięty (close) w linii " + ln);
    }
    void moveVar(Node* e, State& st, Node* at) {
        if (e->k != NK::Name || st.dead) return;
        const std::string n = "'" + nameOf(e->name) + "'";
        const bool mine = fn ? local(e->name) : ck.mod->vars.count(e->name) != 0 || assigned.count(e->name) != 0;
        if (!mine || e->name == thisName()) {
            ck.issue(CheckKind::Ownership, at, "nie można oddać " + n + ": to nie jest zmienna lokalna tej funkcji");
            return;
        }
        Param* p = param(e->name);
        if (valueType(p ? p->type : typeOf(e->name))) return;      // liczby i teksty są kopiowane
        if (p && !lambda && p->mode != ParamMode::Move && !st.owned.count(e->name)) {
            ck.issue(CheckKind::Ownership, at, "nie można oddać parametru " + n + ", bo funkcja go tylko pożycza — zadeklaruj: move " + nameOf(e->name));
            return;
        }
        if (captured.count(e->name)) {
            ck.issue(CheckKind::Ownership, at, "nie można oddać zmiennej " + n + ": używa jej funkcja zagnieżdżona (linia " + std::to_string(captured[e->name]->line) + ")");
            return;
        }
        released.insert(e->name);
        const Pts objs = pts(e, st);
        if (objs.size() == 1 && single(*objs.begin())) st.goneObj[*objs.begin()] = at->line;
        st.gone[e->name] = {Gone::Moved, at->line};
        for (State* t : tryStates) t->gone[e->name] = {Gone::Moved, at->line};
    }
    void assign(int name, State& st) { st.gone.erase(name); st.owned.insert(name); st.res.erase(name); st.vars[name].clear(); }

    // ---- wskazania
    static bool single(const Obj& o, const Checker& ck) {      // jeden konkretny obiekt, a nie „któryś z wielu”
        return !ck.sh->inLoop.count(o.base) && std::find(o.path.begin(), o.path.end(), ELEM) == o.path.end() && o.path.size() < 4;
    }
    bool single(const Obj& o) const { return single(o, ck); }
    Scope* paramScope(const void* base, Param** out = nullptr) {
        for (Scope* s = this; s; s = s->up)
            if (s->fn) for (auto& p : s->fn->params) if (&p == base) { if (out) *out = &p; return s; }
        return nullptr;
    }
    Obj alloc(const void* site) {
        if (!loops.empty()) ck.sh->inLoop.insert(site);
        return Obj{site, {}};
    }
    Pts region(const Obj& o, int f) {
        if (!paramScope(o.base)) return {};
        if (o.path.size() >= 4) return {o};
        Obj x = o;
        x.path.push_back(f);
        return {x};
    }
    Pts field(const Obj& o, int f, const State& st) {
        auto it = st.heap.find({o, f});
        return it != st.heap.end() ? it->second : region(o, f);
    }
    Pts fields(const Pts& v, int f, const State& st) {
        Pts r;
        for (auto& o : v) { Pts x = field(o, f, st); r.insert(x.begin(), x.end()); }
        return r;
    }
    Pts walk(Pts v, const std::vector<int>& path, const State& st) {
        for (int f : path) v = fields(v, f, st);
        return v;
    }
    void put(const Pts& to, int f, const Pts& v, State& st, bool replace) {
        for (auto& o : to) {
            Pts& slot = st.heap.try_emplace({o, f}, replace && to.size() == 1 ? Pts{} : region(o, f)).first->second;
            if (replace && to.size() == 1) slot = v; else slot.insert(v.begin(), v.end());
        }
    }
    static void join(Pts& a, const Pts& b) { a.insert(b.begin(), b.end()); }

    Pts named(int name, const State& st) {
        auto it = st.vars.find(name);
        if (it != st.vars.end()) return it->second;
        if (fn && cls && fieldOf(cls, name) && !owner(name)) {      // pole bez this
            Pts t = named(thisName(), st);
            return fields(t, name, st);
        }
        return up && outer ? up->named(name, *outer) : Pts{};
    }
    Pts fresh(Node* site, const Pts& elems, State& st) {
        if (elems.empty() && site->k == NK::Binary) return {};
        Obj o = alloc(site);
        st.heap[{o, ELEM}] = elems;
        return {o};
    }
    // obiekty, na które może wskazywać wartość wyrażenia (wołane po ex, które zapisuje skutki wywołań)
    Pts pts(Node* e, State& st) {
        if (!e) return {};
        switch (e->k) {
            case NK::Name: return named(e->name, st);
            case NK::Move: case NK::Await: case NK::Walrus: return pts(e->a, st);
            case NK::Attr: {
                Sym b = symOf(e->a);
                if (b.k == Sym::Module || b.k == Sym::Native || b.k == Sym::Class) return {};
                if (ClassRef k = classOf(e->a)) if (Node* p = propertyOf(k, e->name)) if (p->a) return {};
                return fields(pts(e->a, st), e->name, st);
            }
            case NK::Index:
                if (e->list.size() != 1) return {};
                if (e->list[0]->k == NK::Slice) return fresh(e, fields(pts(e->a, st), ELEM, st), st);
                return fields(pts(e->a, st), ELEM, st);
            case NK::List: case NK::Tuple: case NK::Set: {
                Pts v;
                for (Node* x : e->list) join(v, x->k == NK::Starred ? fields(pts(x->a, st), ELEM, st) : pts(x, st));
                return fresh(e, v, st);
            }
            case NK::Dict: {
                Pts v;
                for (size_t i = 0; i < e->list2.size(); i++) join(v, e->list[i] ? pts(e->list2[i], st) : fields(pts(e->list2[i], st), ELEM, st));
                return fresh(e, v, st);
            }
            case NK::ListComp: case NK::SetComp: case NK::DictComp: case NK::GenComp: return fresh(e, compValue[e], st);
            case NK::Ternary: { Pts v = pts(e->a, st); join(v, pts(e->c, st)); return v; }
            case NK::And: case NK::Or: case NK::Coalesce: {
                Pts v = pts(e->a, st);
                join(v, pts(e->b, st));
                for (Node* x : e->list) join(v, pts(x, st));
                return v;
            }
            case NK::Binary: {
                if (e->op != OP_ADD) return {};
                Pts v = fields(pts(e->a, st), ELEM, st);
                join(v, fields(pts(e->b, st), ELEM, st));
                return fresh(e, v, st);
            }
            case NK::Call: { auto it = callValue.find(e); return it == callValue.end() ? Pts{} : it->second; }
            default: return {};
        }
    }
    std::map<Node*, Pts> callValue;

    static std::string text(Node* e) {
        if (!e) return "";
        if (e->k == NK::Name) return nameOf(e->name);
        if (e->k == NK::Attr) return text(e->a) + "." + nameOf(e->name);
        if (e->k == NK::Index) return text(e->a) + "[" + (e->list.size() == 1 && e->list[0]->k == NK::Int ? std::to_string(e->list[0]->ival) : "...") + "]";
        if (e->k == NK::Call) return text(e->a) + "(...)";
        return "...";
    }
    // zmiana obiektów `objs`, do których prowadzi wyrażenie `path`
    void writeObjs(const Pts& objs, Node* path, Node* at, const std::string& how, State& st) {
        if (st.dead) return;
        for (auto& o : objs) {
            Param* p = nullptr;
            Scope* o2 = paramScope(o.base, &p);
            if (!o2) continue;
            if (o2 == this && sum) sum->writes.insert(o);
            if (o2->lambda || p->name == thisName() || p->mode != ParamMode::Read || p->kind != ParamKind::Normal || valueType(p->type)) continue;
            const std::string t = text(path);
            ck.issue(CheckKind::Ownership, at, how + " zmienia " + (o.path.empty() ? "" : "zawartość ") + (o.path.empty() ? "parametr '" : "parametru '") + nameOf(p->name) + "'" +
                     (t.empty() || t == nameOf(p->name) ? "" : " (przez '" + t + "')") + ", który funkcja '" + o2->fn->name +
                     "' tylko pożycza do odczytu — zadeklaruj: mut " + nameOf(p->name), nullptr, 0, p);
            return;
        }
    }
    // skutki wywołania funkcji Axiom według jej streszczenia; wynik trafia do callValue
    void apply(Node* call, FuncDecl* f, Mod* m, ClassRef c, const std::map<const void*, std::pair<Pts, Node*>>& args, State& st) {
        const Summary s = ck.summary(f, m, c);
        for (auto& w : s.writes) {
            auto it = args.find(w.base);
            if (it == args.end()) continue;
            const Param* p = static_cast<const Param*>(w.base);
            if (p->mode == ParamMode::Read && p->name != thisName()) continue;      // błąd zgłasza sama ta funkcja
            if (w.path.empty()) { if (p->name == thisName() && sum) writeObjs(it->second.first, it->second.second, call, "'" + f->name + "'", st); continue; }
            writeObjs(walk(it->second.first, w.path, st), it->second.second, call, "wywołanie '" + f->name + "'", st);
        }
        std::set<Obj> done;
        std::function<Pts(const Pts&, int)> map = [&](const Pts& v, int depth) {
            Pts r;
            for (auto& o : v) {
                auto it = args.find(o.base);
                if (it != args.end()) { join(r, walk(it->second.first, o.path, st)); continue; }
                bool isParam = false;
                for (auto& p : f->params) if (&p == o.base) isParam = true;
                if (isParam || depth > 3) continue;
                auto& id = ck.sh->synth[{call, o.base}];
                if (!id) id = std::make_unique<char>();
                Obj n = alloc(id.get());
                r.insert(n);
                if (!done.insert(o).second) continue;
                for (auto& h : s.heap) if (h.first.first == o) put({n}, h.first.second, map(h.second, depth + 1), st, true);
            }
            return r;
        };
        for (auto& h : s.heap) {
            auto it = args.find(h.first.first.base);
            if (it == args.end()) continue;
            const Pts to = walk(it->second.first, h.first.first.path, st), v = map(h.second, 0);
            if (!v.empty()) put(to, h.first.second, v, st, false);
        }
        if (!f->hasYield) callValue[call] = map(s.ret, 0);
    }
    // wbudowane kolekcje: co zapisują i co zwracają ich metody
    void containerCall(Node* e, State& st) {
        const std::string m = nameOf(e->a->name);
        const Pts recv = pts(e->a->a, st);
        auto arg = [&](size_t i) { return i < e->list.size() ? pts(e->list[i]->a, st) : Pts{}; };
        const size_t n = e->list.size();
        if (n && (m == "append" || m == "add" || m == "insert" || m == "push")) put(recv, ELEM, arg(n - 1), st, false);
        else if (n && (m == "extend" || m == "update")) put(recv, ELEM, fields(arg(0), ELEM, st), st, false);
        else if (m == "setdefault" && n) { put(recv, ELEM, arg(1), st, false); callValue[e] = fields(recv, ELEM, st); }
        else if (m == "pop" || m == "get" || m == "popitem") { Pts v = fields(recv, ELEM, st); if (m != "popitem") join(v, arg(1)); callValue[e] = v; }
        else if (m == "copy" || m == "values") callValue[e] = fresh(e, fields(recv, ELEM, st), st);
        else if (m == "items") {
            auto& id = ck.sh->synth[{e, nullptr}];
            if (!id) id = std::make_unique<char>();
            Obj pair = alloc(id.get());
            st.heap[{pair, ELEM}] = fields(recv, ELEM, st);
            callValue[e] = fresh(e, {pair}, st);
        }
    }
    void builtinCall(Node* e, const std::string& n, State& st) {
        if (e->list.empty()) return;
        const Pts v = fields(pts(e->list[0]->a, st), ELEM, st);
        if (n == "list" || n == "sorted" || n == "tuple" || n == "set" || n == "reversed" || n == "dict") callValue[e] = fresh(e, v, st);
        else if (n == "next") callValue[e] = v;
        else if (n == "enumerate" || n == "zip") {
            Pts all;
            for (Node* a : e->list) join(all, fields(pts(a->a, st), ELEM, st));
            auto& id = ck.sh->synth[{e, nullptr}];
            if (!id) id = std::make_unique<char>();
            Obj pair = alloc(id.get());
            st.heap[{pair, ELEM}] = all;
            callValue[e] = fresh(e, {pair}, st);
        }
    }
    // a, b = b, a: każdy cel dostaje tylko swoją wartość; sama zamiana nazw nie tworzy drugiej nazwy tego samego obiektu
    std::set<std::pair<int, int>> swapped;
    bool bindParallel(Node* t, Node* e, State& st) {
        if (!e || t->k != NK::Tuple || e->k != NK::Tuple || t->list.size() != e->list.size()) return false;
        for (Node* x : t->list) if (x->k == NK::Starred) return false;
        for (Node* x : e->list) if (x->k == NK::Starred) return false;
        std::vector<Pts> v;
        std::multiset<int> to, from;
        for (Node* x : e->list) { v.push_back(pts(x, st)); from.insert(x->k == NK::Name ? x->name : -1); }
        for (Node* x : t->list) to.insert(x->k == NK::Name ? x->name : -2);
        if (to == from) for (int a : to) for (int b : to) if (a != b) swapped.insert({a, b});
        for (size_t i = 0; i < v.size(); i++) bind(t->list[i], v[i], st);
        return true;
    }
    void bind(Node* t, const Pts& v, State& st) {        // cel przypisania dostaje wartość (po target)
        if (!t) return;
        switch (t->k) {
            case NK::Name:
                if (fn && cls && !local(t->name) && !owner(t->name) && fieldOf(cls, t->name)) { put(named(thisName(), st), t->name, v, st, true); st.vars.erase(t->name); return; }
                for (auto& o : v) st.goneObj.erase(o);
                st.vars[t->name] = v;
                return;
            case NK::Tuple: case NK::List: { Pts x = fields(v, ELEM, st); for (Node* y : t->list) bind(y->k == NK::Starred ? nullptr : y, x, st); return; }
            case NK::Attr: put(pts(t->a, st), t->name, v, st, true); return;
            case NK::Index: put(pts(t->a, st), ELEM, v, st, false); return;
            default: return;
        }
    }

    // zapis do obiektu osiągalnego przez `path` (pole, element, metoda zmieniająca, argument mut)
    void write(Node* path, Node* at, const std::string& how, State& st) {
        if (!writeName(path, at, how, st) || sum) writeObjs(pts(path, st), path, at, how, st);
    }
    bool writeName(Node* path, Node* at, const std::string& how, State& st) {
        Node* r = rootOf(path);
        if (!r || r->name == thisName()) return false;
        int name = r->name;
        Scope* o = owner(name);
        for (int i = 0; o && i < 8; i++) {      // y = x: zapis przez y zmienia x
            auto a = o->aliases.find(name);
            if (a == o->aliases.end()) break;
            name = a->second->name;
            o = o->owner(name);
        }
        if (!o || o->lambda) return false;
        Param* p = o->param(name);
        if (!p || p->mode != ParamMode::Read || p->kind != ParamKind::Normal || valueType(p->type)) return false;
        if (o == this && st.owned.count(name)) return false;
        ck.issue(CheckKind::Ownership, at, how + " zmienia parametr '" + nameOf(name) + "', który funkcja '" + o->fn->name +
                 "' tylko pożycza do odczytu — zadeklaruj: mut " + nameOf(name), nullptr, 0, p);
        return true;
    }
    void structural(Node* recv, Node* at, State& st) {     // zmiana kolekcji, po której idzie pętla
        std::string p = pathOf(recv);
        const Pts objs = pts(recv, st);
        if (objs.size() == 1 && single(*objs.begin()))
            for (size_t i = 0; i < loops.size(); i++)
                if (loops[i].path != p && loops[i].objs == objs && (int)i + 1 < exitDepth)
                    ck.issue(CheckKind::Ownership, at, "zmiana '" + text(recv) + "' w pętli, która przechodzi po tym samym obiekcie (linia " +
                             std::to_string(loops[i].at->line) + ") — przejdź po kopii: list(...)");
        if (p.empty()) return;
        for (size_t i = 0; i < loops.size(); i++)
            if (loops[i].path == p && (int)i + 1 < exitDepth)
                ck.issue(CheckKind::Ownership, at, "zmiana '" + p + "' w pętli, która po nim przechodzi (linia " + std::to_string(loops[i].at->line) +
                         ") — przejdź po kopii: list(" + p + ")");
    }
    // czy metoda `m` na obiekcie `recv` go zmienia
    bool mutates(Node* recv, int m) {
        if (ClassRef c = classOf(recv)) if (!methodsOf(c, m).empty()) return ck.mutation.method(c, m);
        if (!isMutator(nameOf(m))) return false;
        if (recv->k == NK::Name && containerType(typeOf(recv->name))) return true;
        return !ck.methodNames.count(m);
    }
    void target(Node* t, State& st) {
        if (!t) return;
        switch (t->k) {
            case NK::Name: assign(t->name, st); return;
            case NK::Tuple: case NK::List: for (Node* x : t->list) target(x, st); return;
            case NK::Starred: target(t->a, st); return;
            case NK::Attr: case NK::Index:
                if (t->k == NK::Attr) if (ClassRef k = classOf(t->a)) if (Node* p = propertyOf(k, t->name)) if (p->b && p->b->fn) need(t, needsOf({p->b->fn}), show(t));
                write(t->a, t, t->k == NK::Attr ? "przypisanie do pola" : "przypisanie do elementu", st);
                borrow(t->a, st);
                for (Node* x : t->list) ex(x, st);
                return;
            default: ex(t, st);
        }
    }

    // argumenty wywołania funkcji Axiom: tryby parametrów i aliasy
    // m / c: moduł i klasa funkcji, self: obiekt, na którym wołana jest metoda (konstruktor: tworzony obiekt)
    void bindArgs(Node* call, const std::vector<FuncDecl*>& fns, bool method, State& st, std::set<Node*>& moved, Mod* m, ClassRef c = {}, const Pts& self = {}, Node* selfAt = nullptr) {
        FuncDecl* f = nullptr;
        int hits = 0;
        for (FuncDecl* x : fns) {
            size_t off = method && x->isMethod ? 1 : 0;
            if (fns.size() == 1 || x->params.size() == call->list.size() + off) { f = x; hits++; }
        }
        if (hits != 1) return;
        std::vector<std::pair<Param*, Node*>> bound;
        size_t i = f->isMethod ? 1 : 0;
        for (Node* a : call->list) {
            if (a->k == NK::ArgStar || a->k == NK::ArgDStar) break;
            if (a->k == NK::ArgKw) { for (auto& p : f->params) if (p.name == a->name) bound.push_back({&p, a->a}); continue; }
            if (i < f->params.size() && f->params[i].kind == ParamKind::Normal) bound.push_back({&f->params[i++], a->a});
        }
        std::map<const void*, std::pair<Pts, Node*>> args;
        for (auto& [p, a] : bound) args[p] = {pts(a, st), a};
        if (f->isMethod && !f->params.empty()) args[&f->params[0]] = {self, selfAt};
        for (auto& [p, a] : bound) {
            const Pts& v = args[p].first;
            if (p->mode == ParamMode::Mut) {
                if (v.size() == 1 && single(*v.begin()))
                    for (auto& [q, b] : bound)
                        if (q != p && !valueType(q->type) && !overlap(regionOf(a), regionOf(b)) && !(a->k == NK::Name && b->k == NK::Name && swapped.count({a->name, b->name})) && reaches(args[q].first, *v.begin(), st))
                            ck.issue(CheckKind::Ownership, b, "'" + text(b) + "' prowadzi do obiektu '" + text(a) + "', który wywołanie '" + f->name + "' zmienia (mut " + nameOf(p->name) + ")");
                write(a, a, "przekazanie do 'mut " + nameOf(p->name) + "' w '" + f->name + "'", st);
                std::string r = regionOf(a);
                for (auto& [q, b] : bound)
                    if (q != p && !valueType(q->type) && overlap(r, regionOf(b)))
                        ck.issue(CheckKind::Ownership, b, "'" + regionOf(b) + "' jest jednocześnie zmieniane (mut " + nameOf(p->name) + ") i przekazane jako '" +
                                 nameOf(q->name) + "' w wywołaniu '" + f->name + "'");
            } else if (p->mode == ParamMode::Move && !valueType(p->type)) {
                if (a->k == NK::Name) moved.insert(a);
                for (auto& o : v) {      // cudzy obiekt pod inną nazwą
                    Param* q = nullptr;
                    Scope* s = o.path.empty() ? paramScope(o.base, &q) : nullptr;
                    if (!s || s->lambda || q->mode != ParamMode::Read || q->kind != ParamKind::Normal || q->name == thisName() || (a->k == NK::Name && a->name == q->name)) continue;
                    ck.issue(CheckKind::Ownership, a, "nie można oddać '" + text(a) + "': to pożyczony parametr '" + nameOf(q->name) + "' — zadeklaruj: move " + nameOf(q->name));
                    break;
                }
            }
        }
        apply(call, f, m ? m : ck.mod, c, args, st);
    }
    bool reaches(const Pts& from, const Obj& what, const State& st) {      // przez pola i elementy zapisane w tej funkcji
        Pts seen = from, now = from;
        for (int depth = 0; depth < 4 && !now.empty(); depth++) {
            if (now.count(what)) return true;
            Pts next;
            for (auto& h : st.heap) if (now.count(h.first.first)) for (auto& o : h.second) if (seen.insert(o).second) next.insert(o);
            now = std::move(next);
        }
        return false;
    }

    void construct(Node* e, ClassRef k, State& st, std::set<Node*>& moved) {
        const Obj o = alloc(e);
        for (auto it = st.heap.begin(); it != st.heap.end();) if (it->first.first == o) it = st.heap.erase(it); else ++it;
        auto con = methodsOf(k, intern("__init__"));
        if (!con.empty()) bindArgs(e, con, true, st, moved, k.m, k, {o}, e);
        else {                      // konstruktor automatyczny: argumenty trafiają do pól
            std::vector<int> names;
            auto all = linear(k);
            for (auto r = all.rbegin(); r != all.rend(); ++r)
                if (r->c->body) for (Node* s : r->c->body->list) if (s && s->k == NK::Decl && !s->flag && !s->flag2) names.push_back(s->name);
            size_t i = 0;
            for (Node* a : e->list) {
                if (a->k == NK::ArgKw) put({o}, a->name, pts(a->a, st), st, true);
                else if (a->k == NK::ArgPos && i < names.size()) put({o}, names[i++], pts(a->a, st), st, true);
            }
        }
        callValue[e] = {o};
    }

    void call(Node* e, State& st) {
        callValue.erase(e);
        Node* c = e->a;
        std::set<Node*> moved;
        bool nativeFree = false;
        if (c->k == NK::Attr) {
            Sym base = symOf(c->a);
            if (base.k == Sym::Module || base.k == Sym::Native) {
                Sym s = moduleAttr(base, c->name);
                mention(c, s);
                if (s.k == Sym::Funcs) bindArgs(e, *s.fns, false, st, moved, s.mod);
                if (s.k == Sym::Class) construct(e, s.cls, st, moved);
                nativeFree = base.native == "ffi" && nameOf(c->name) == "free";
            } else {
                std::string m = nameOf(c->name);
                if (c->a->k == NK::Name && m == "close" && st.res.count(c->a->name) && st.res[c->a->name] == Gone::Closed) {
                    for (Node* a : e->list) ex(a->a, st);
                    if (!st.gone.count(c->a->name) && !captured.count(c->a->name)) st.gone[c->a->name] = {Gone::Closed, e->line};
                    return;
                }
                borrow(c->a, st);
                if (ClassRef k = base.k == Sym::Class ? base.cls : classOf(c->a)) {
                    auto ms = methodsOf(k, c->name);
                    need(c, needsOf(ms), show(c).empty() ? m : show(c));
                    if (!ms.empty()) bindArgs(e, ms, true, st, moved, k.m, k, pts(c->a, st), c->a);
                    else if (base.k != Sym::Class) containerCall(e, st);
                } else containerCall(e, st);
                if (base.k != Sym::Class && mutates(c->a, c->name)) {
                    write(c->a, c, "metoda '" + m + "'", st);
                    if (isMutator(m)) structural(c->a, c, st);
                }
            }
        } else if (c->k == NK::Name || c->k == NK::GenericInst) {
            Sym s = symOf(c);
            Node* nm = c->k == NK::Name ? c : c->a;
            if (nm->k == NK::Name && s.k != Sym::Var) {
                mention(c, s);
                static const int del1 = intern("__delitem__"), del2 = intern("__delslice__"), del3 = intern("delattr");
                if ((nm->name == del1 || nm->name == del2 || nm->name == del3) && !e->list.empty()) {
                    write(e->list[0]->a, e, "'del'", st);
                    if (nm->name != del3) structural(e->list[0]->a, e, st);
                }
            } else ex(c, st);
            if (s.k == Sym::Funcs) bindArgs(e, *s.fns, false, st, moved, s.mod);
            else if (s.k == Sym::Class) construct(e, s.cls, st, moved);
            else if (s.k != Sym::Var && c->k == NK::Name) builtinCall(e, nameOf(c->name), st);
        } else ex(c, st);
        // gpu.atomic_add(bufor, i, v) zmienia bufor; cuda.launch(kernel, ...)(argumenty) przekazuje je do parametrów kernela
        auto builtinAttr = [&](Node* x, const char* mod) { return x && x->k == NK::Attr && x->a->k == NK::Name && nameOf(x->a->name) == mod && resolve(x->a->name).k == Sym::None; };
        if (builtinAttr(c, "gpu") && nameOf(c->name).compare(0, 7, "atomic_") == 0 && !e->list.empty()) write(e->list[0]->a, c, "'gpu." + nameOf(c->name) + "'", st);
        if (c->k == NK::Call && builtinAttr(c->a, "cuda") && nameOf(c->a->name) == "launch" && !c->list.empty()) {
            Sym s = symOf(c->list[0]->a);
            if (s.k == Sym::Funcs) bindArgs(e, *s.fns, false, st, moved, s.mod);
        }
        for (Node* a : e->list) borrow(a->a, st);
        for (Node* a : moved) moveVar(a, st, a);
        if (nativeFree && e->list.size() == 1 && e->list[0]->a->k == NK::Name) {
            int n = e->list[0]->a->name;
            released.insert(n);
            if (!captured.count(n) && (fn ? local(n) : true)) { st.gone[n] = {Gone::Freed, e->line}; for (State* t : tryStates) t->gone[n] = {Gone::Freed, e->line}; }
        }
    }

    // odczyt, który nie zatrzymuje wartości (argument, odbiorca metody, operand)
    void borrow(Node* e, State& st) {
        if (e && e->k == NK::Name) { useVar(e, st); mention(e, resolve(e->name)); }
        else ex(e, st);
    }

    void nestedFn(Node* e, FuncDecl* f, bool lam, ClassRef c, State& st) {
        std::map<int, Node*> names;
        namesIn(f->body, names);
        for (auto& [n, at] : names) if (!st.dead && st.gone.count(n) && st.gone[n].why != Gone::Closed && !std::any_of(f->params.begin(), f->params.end(), [&, id = n](const Param& p) { return p.name == id; })) useVar(at, st);
        for (auto& p : f->params) ex(p.deflt, st);
        Scope s(ck, this, f, lam, c);
        s.outer = &st;
        s.run(f->body, f->exprBody);
        (void)e;
    }
    void branch(State& st, const std::vector<std::function<void(State&)>>& alts) {
        State base = st, res;
        res.dead = true;
        for (auto& f : alts) { State s = base; f(s); merge(res, s); }
        st = res;
    }

    void ex(Node* e, State& st) {
        if (!e) return;
        switch (e->k) {
            case NK::Name: useVar(e, st); released.insert(e->name); mention(e, resolve(e->name)); return;
            case NK::Attr: {
                Sym base = symOf(e->a);
                if (base.k == Sym::Module || base.k == Sym::Native) { mention(e, moduleAttr(base, e->name)); return; }
                static const std::set<std::string> afterClose = {"closed", "name", "mode", "path"};
                if (e->a->k == NK::Name && st.gone.count(e->a->name) && st.gone[e->a->name].why == Gone::Closed && afterClose.count(nameOf(e->name))) return;
                borrow(e->a, st);
                if (ClassRef k = classOf(e->a)) {
                    need(e, needsOf(methodsOf(k, e->name)), show(e));
                    if (Node* p = propertyOf(k, e->name)) if (p->a && p->a->fn) need(e, needsOf({p->a->fn}), show(e));
                }
                return;
            }
            case NK::Index: borrow(e->a, st); for (Node* x : e->list) borrow(x, st); return;
            case NK::Binary: borrow(e->a, st); borrow(e->b, st); return;
            case NK::Compare: for (Node* x : e->list) borrow(x, st); return;
            case NK::Unary: case NK::Not: case NK::FmtPart: borrow(e->a, st); return;
            case NK::Call: call(e, st); return;
            case NK::Move: useVar(e->a, st); moveVar(e->a, st, e); return;
            case NK::Lambda: nestedFn(e, e->fn, true, cls, st); return;
            case NK::And: case NK::Or: case NK::Coalesce: {
                std::vector<Node*> parts;
                for (Node* x : {e->a, e->b}) if (x) parts.push_back(x);
                for (Node* x : e->list) parts.push_back(x);
                for (size_t i = 0; i < parts.size(); i++) {
                    if (i == 0) borrow(parts[i], st);
                    else branch(st, {[&](State& s) { ex(parts[i], s); }, [](State&) {}});
                }
                return;
            }
            case NK::Ternary: borrow(e->b, st); branch(st, {[&](State& s) { ex(e->a, s); }, [&](State& s) { ex(e->c, s); }}); return;
            case NK::Walrus: ex(e->a, st); if (e->name >= 0) { assign(e->name, st); st.vars[e->name] = pts(e->a, st); } return;
            case NK::ListComp: case NK::SetComp: case NK::DictComp: case NK::GenComp: {
                const auto saved = st.vars;          // zmienne listy składanej nie wychodzą poza nią
                for (int pass = 0; pass < 2; pass++) {
                    for (Node* f : e->list) if (f && f->k == NK::CompFor) { borrow(f->b, st); Pts v = fields(pts(f->b, st), ELEM, st); target(f->a, st); bind(f->a, v, st); for (Node* c : f->list) ex(c, st); }
                    ex(e->a, st);
                    ex(e->b, st);
                }
                compValue[e] = pts(e->k == NK::DictComp ? e->b : e->a, st);
                st.vars = saved;
                return;
            }
            case NK::Query:
                for (Node* x : e->list2) ex(x, st);
                for (int pass = 0; pass < 2; pass++)
                    for (Node* q : e->list) {
                        ex(q->a, st);
                        if (q->name >= 0) assign(q->name, st);
                        ex(q->b, st); ex(q->c, st);
                        for (Node* x : q->list) ex(x, st);
                        if (q->name2 >= 0) assign(q->name2, st);
                    }
                return;
            case NK::IfExpr: case NK::MatchExpr: case NK::DoBlock: stmt(e, st); return;
            default:
                for (Node* x : {e->a, e->b, e->c, e->d}) ex(x, st);
                for (Node* x : e->list) ex(x, st);
                for (Node* x : e->list2) ex(x, st);
        }
    }

    void block(Node* b, State& st) {
        if (!b) return;
        if (b->k != NK::Block) { stmt(b, st); return; }
        const int saved = exitDepth;
        if (!b->list.empty() && b->list.back()) {
            NK k = b->list.back()->k;
            if (k == NK::Return || k == NK::Raise) exitDepth = 0;
            else if (k == NK::Break && !loops.empty()) exitDepth = std::min(exitDepth, (int)loops.size());
        }
        // zmienne zadeklarowane w bloku (x: T = ...) znikają za nim: przywracamy stan zewnętrznych o tej samej nazwie
        for (Node* s : b->list) stmt(s, st);
        exitDepth = saved;
    }
    void loop(Node* iter, Node* at, const std::function<void(State&)>& body, State& st) {
        State entry = st;
        loops.push_back({iter ? pathOf(iter) : "", at, iter ? pts(iter, st) : Pts{}});
        const int saved = exitDepth;
        exitDepth = 1 << 30;
        for (int pass = 0; pass < 2; pass++) {       // drugie przejście widzi stan po poprzednim obiegu
            State s = st;
            breaks.push_back({});
            breaks.back().dead = true;
            body(s);
            State b = breaks.back();
            breaks.pop_back();
            merge(st, s);
            merge(st, b);
        }
        exitDepth = saved;
        loops.pop_back();
        merge(st, entry);
    }
    std::vector<State> breaks;

    bool resource(Node* e, Gone& kind) {
        if (!e || e->k != NK::Call) return false;
        Node* c = e->a;
        if (c->k == NK::Name) {
            Sym s = resolve(c->name);
            static const int openId = intern("open");
            if (c->name == openId && s.k == Sym::NativeFn) { kind = Gone::Closed; return true; }
            return false;
        }
        if (c->k != NK::Attr) return false;
        Sym b = symOf(c->a);
        std::string n = nameOf(c->name);
        if (b.k != Sym::Native) return false;
        if (b.native == "ffi" && n == "alloc") { kind = Gone::Freed; return true; }
        if ((b.native == "socket" && (n == "socket" || n == "create_connection")) || (b.native == "sqlite3" && n == "connect") ||
            (b.native == "gzip" && n == "open")) { kind = Gone::Closed; return true; }
        return false;
    }
    static bool kernelType(TypeNode* t) {
        if (!t || !t->alts.empty() || t->optional) return false;
        static const std::set<std::string> num = {"int", "i8", "i16", "i32", "i64", "isize", "u8", "u16", "u32", "u64", "usize", "f32", "f64", "float", "bool"};
        static const std::set<std::string> elem = {"f32", "f64", "float", "i32", "i64", "int", "u8"};
        if (t->name == "buffer") return t->args.size() == 1 && kernelType(t->args[0]) && elem.count(t->args[0]->name) != 0;
        if (t->name == "tensor") return t->args.size() >= 2 && t->args.size() <= 5 && kernelType(t->args[0]) && (elem.count(t->args[0]->name) || t->args[0]->name == "bool");
        return num.count(t->name) != 0;
    }
    void decorators(std::vector<Node*>& decs, FuncDecl* f) {
        for (Node* d : decs) {
            Node* e = d && d->k == NK::Call ? d->a : d;
            if (e && e->k == NK::Name && resolve(e->name).k == Sym::None) {
                const std::string n = nameOf(e->name);
                if (n == "cuda" || n == "device") kernel(d, n, f);
            }
            ex(d, *scratch());
        }
    }
    void kernel(Node* d, const std::string& n, FuncDecl* f) {
        auto bad = [&](const std::string& m) { ck.issue(CheckKind::Gpu, d, "@" + n + ": " + m); };
        if (!f) { bad("dekorator działa tylko na funkcjach"); return; }
        if (f->isMethod || f->isAsync || f->hasYield || f->noBody || !f->typeParams.empty()) {
            bad("metody, funkcje async, generatory i funkcje generyczne nie mogą działać na GPU");
            return;
        }
        for (auto& p : f->params) {
            const std::string pn = nameOf(p.name);
            if (p.kind != ParamKind::Normal || p.kwOnly) bad("parametr '" + pn + "' — kernel przyjmuje tylko zwykłe parametry");
            else if (!p.type) bad("parametr '" + pn + "' nie ma typu (liczby, bool, buffer<T>, tensor<T, ?>)");
            else if (!kernelType(p.type)) bad("typ parametru '" + pn + "' (dozwolone: liczby, bool, buffer<f32 | f64 | i32 | i64 | u8>, tensor<T, wymiary>)");
        }
        if (n == "cuda" && f->ret && f->ret->name != "none") bad("kernel nie może zwracać wartości — wynik zapisz do bufora (mut)");
    }
    State* scratch() { static State s; s = State(); return &s; }

    void stmt(Node* s, State& st) {
        if (!s) return;
        switch (s->k) {
            case NK::Block: block(s, st); return;
            case NK::Assign: {
                if (s->a && s->a->k == NK::Name && s->list.size() == 1 && s->list[0]->k == NK::Name) { useVar(s->a, st); released.insert(s->a->name); mention(s->a, resolve(s->a->name)); }
                else ex(s->a, st);
                const Pts v = pts(s->a, st);
                for (Node* t : s->list) { target(t, st); if (!bindParallel(t, s->a, st)) bind(t, v, st); }
                if (s->list.size() == 1 && s->list[0]->k == NK::Name) bindResource(s->list[0]->name, s->a, s, st);
                return;
            }
            case NK::Decl:
                ex(s->a, st);
                { const Pts v = pts(s->a, st); assign(s->name, st); st.vars[s->name] = v; }
                bindResource(s->name, s->a, s, st);
                return;
            case NK::AugAssign:
                borrow(s->a, st);
                ex(s->b, st);
                if (s->a->k == NK::Name) {
                    if (s->b->k == NK::List || s->b->k == NK::ListComp || containerType(typeOf(s->a->name))) write(s->a, s, "operator przypisania", st);
                } else write(s->a->a, s->a, s->a->k == NK::Attr ? "przypisanie do pola" : "przypisanie do elementu", st);
                return;
            case NK::ExprStmt: borrow(s->a, st); return;
            case NK::Return: case NK::Raise:
                ex(s->a, st); ex(s->b, st);
                if (sum && !st.dead) { if (s->k == NK::Return) join(sum->ret, pts(s->a, st)); leave(st); }
                st.dead = true;
                return;
            case NK::Break: if (!breaks.empty()) merge(breaks.back(), st); st.dead = true; return;
            case NK::Continue: if (!breaks.empty()) merge(breaks.back(), st); st.dead = true; return;
            case NK::If: case NK::IfExpr: {
                State cur = st, res;
                res.dead = true;
                for (size_t i = 0; i < s->list.size(); i++) {
                    borrow(s->list[i], cur);
                    State b = cur;
                    block(s->list2[i], b);
                    merge(res, b);
                }
                if (s->c) block(s->c, cur);
                merge(res, cur);
                st = res;
                return;
            }
            case NK::While:
                loop(nullptr, s, [&](State& x) { borrow(s->a, x); block(s->b, x); }, st);
                block(s->c, st);
                return;
            case NK::For: {
                borrow(s->b, st);
                Node* it = s->b;
                if (it->k == NK::Call && it->a->k == NK::Name && nameOf(it->a->name) == "enumerate" && !it->list.empty()) it = it->list[0]->a;
                loop(it, s, [&](State& x) { const Pts v = fields(pts(s->b, x), ELEM, x); target(s->a, x); bind(s->a, v, x); block(s->c, x); }, st);
                block(s->d, st);
                return;
            }
            case NK::Try: {
                State before = st, moved;
                tryStates.push_back(&moved);
                block(s->a, st);
                tryStates.pop_back();
                State h = before;
                for (auto& g : moved.gone) h.gone[g.first] = g.second;
                State res = st;
                if (s->b) block(s->b, res);
                for (Node* c : s->list) {
                    State x = h;
                    ex(c->a, x);
                    if (c->name >= 0) assign(c->name, x);
                    block(c->b, x);
                    merge(res, x);
                }
                if (s->c) { bool d = res.dead; if (d) { res = h; } block(s->c, res); res.dead = res.dead || d; }
                st = res;
                return;
            }
            case NK::With:
                for (Node* w : s->list) { ex(w->a, st); target(w->b, st); }
                block(s->c, st);
                return;
            case NK::Match: case NK::MatchExpr: {
                borrow(s->a, st);
                State res;
                res.dead = true;
                for (Node* c : s->list) {
                    State x = st;
                    patternNames(c->a, [&](int n) { assign(n, x); });
                    if (c->b) borrow(c->b, x);
                    if (c->flag) block(c->c, x); else ex(c->c, x);
                    merge(res, x);
                }
                if (s->k == NK::Match || res.dead) merge(res, st);
                st = res;
                return;
            }
            case NK::DoBlock: block(s->a, st); return;
            case NK::Defer: {
                State x = st;                       // wykona się na końcu funkcji
                ex(s->a, x);
                return;
            }
            case NK::FuncDef: decorators(s->fn->decorators, s->fn); nestedFn(s, s->fn, false, s->fn->isMethod ? ClassRef{} : cls, st); return;
            case NK::ClassDef: classDef(s, st); return;
            case NK::Test: {
                if (s->fn) for (auto& p : s->fn->params) ex(p.deflt, st);
                Scope t(ck, this, s->fn ? s->fn : testFn(), false, {});
                t.pre = s->b;
                t.run(s->a, false);
                return;
            }
            default: ex(s, st);
        }
    }
    static FuncDecl* testFn() { static FuncDecl* f = [] { auto* d = new FuncDecl(); d->name = "test"; d->needs = NEED_ALL; return d; }(); return f; }
    Node* pre = nullptr;                       // warunek where testu

    void bindResource(int name, Node* value, Node* at, State& st) {
        Gone k;
        if (!resource(value, k)) return;
        st.res[name] = k;
        if (k == Gone::Freed) allocs.emplace(name, at);
    }

    void classDef(Node* s, State& st) {
        ClassDecl* c = s->cls;
        decorators(c->decorators, nullptr);
        for (Node* b : c->bases) ex(b, st);
        ClassRef r{c, ck.mod};
        if (!c->body) return;
        for (Node* m : c->body->list) {
            if (!m) continue;
            if (m->k == NK::FuncDef) { decorators(m->fn->decorators, m->fn); if (m->fn->body) nestedFn(m, m->fn, false, r, st); }
            else if (m->k == NK::PropDef) { for (Node* a : {m->a, m->b}) if (a && a->fn) nestedFn(a, a->fn, false, r, st); ex(m->c, st); }
            else if (m->k == NK::Decl) ex(m->a, st);
            else stmt(m, st);
        }
    }

    void prepare(Node* body) {
        assignedIn(body, assigned, nested, imports);
        std::function<void(Node*)> scan = [&](Node* n) {
            if (!n) return;
            if (n->k == NK::Lambda || n->k == NK::FuncDef) { if (n->fn) freeNames(n->fn, captured, !fn); return; }
            if (n->k == NK::ClassDef) { namesIn(n->cls->body, captured, !fn); return; }
            if (n->k == NK::Defer) { namesIn(n->a, captured); std::map<int, Node*> x; namesIn(n->a, x); for (auto& p : x) released.insert(p.first); }
            if (n->k == NK::Decl && n->type) declared[n->name] = n->type;
            Node* t = n->k == NK::Assign && n->list.size() == 1 && n->list[0]->k == NK::Name ? n->list[0] : n->k == NK::Decl ? n : nullptr;
            if (t && n->a && assigned[t->name] == 1) {
                if (n->a->k == NK::Name && !param(t->name)) aliases[t->name] = n->a;
                if (n->a->k == NK::Call) created[t->name] = n->a;
            }
            for (Node* x : {n->a, n->b, n->c, n->d}) scan(x);
            for (Node* x : n->list) scan(x);
            for (Node* x : n->list2) scan(x);
        };
        scan(body);
    }
    void leave(const State& st) { for (auto& h : st.heap) join(sum->heap[h.first], h.second); }
    void run(Node* body, bool expr) {
        if (!body) return;
        prepare(body);
        State st;
        if (outer) st.heap = outer->heap;
        if (fn) for (auto& p : fn->params) if (!valueType(p.type)) st.vars[p.name] = {Obj{&p, {}}}; else st.vars[p.name] = {};
        ex(pre, st);
        if (expr) { ex(body, st); if (sum) join(sum->ret, pts(body, st)); }
        else block(body, st);
        if (sum && !st.dead) leave(st);
        for (auto& [n, at] : allocs)
            if (!released.count(n) && !captured.count(n))
                ck.issue(CheckKind::Ownership, at, "pamięć '" + nameOf(n) + "' z ffi.alloc nigdy nie jest zwalniana — dodaj: defer ffi.free(" + nameOf(n) + ");");
    }
};

const Summary& Checker::summary(FuncDecl* f, Mod* m, ClassRef c) {
    auto [it, added] = sh->sums.try_emplace(f);
    if (!added || !f->body || f->noBody) return it->second;      // także rekurencja: streszczenie jeszcze puste
    static const CheckOptions none;
    Checker quiet{m, none, {}, {}, {}, {}};
    quiet.sh = sh;
    quiet.silent = true;
    quiet.methodNames = methodNames;
    Summary s;
    Scope sc(quiet, nullptr, f, false, c);
    sc.sum = &s;
    sc.run(f->body, f->exprBody);
    s.ready = true;
    return sh->sums[f] = std::move(s);
}

} // namespace

// ======================================================================= interfejs
const char* checkKindName(CheckKind k) {
    return k == CheckKind::Gpu ? "błąd GPU" : k == CheckKind::Ownership ? "błąd własności" : "błąd zależności";
}

std::vector<CheckIssue> checkProgram(Node* prog, const std::string& file, const CheckOptions& opt) {
    Mod m;
    m.file = file;
    collectDecls(prog, m);
    Checker ck{&m, opt, {}, {}, {}, {}};
    for (auto& c : m.classes) if (c.second->body) for (Node* s : c.second->body->list) if (s && s->k == NK::FuncDef) ck.methodNames.insert(s->fn->nameId);
    Scope top(ck, nullptr, nullptr, false, {});
    top.run(prog, false);
    std::stable_sort(ck.out.begin(), ck.out.end(), [](auto& a, auto& b) { return a.line != b.line ? a.line < b.line : a.col < b.col; });
    return ck.out;
}

void clearCheckCache() { modCache().clear(); }

static SyntaxError toError(const CheckIssue& i, const std::string& file) {
    SyntaxError e(i.msg, file, i.line, i.col);
    e.kind = checkKindName(i.kind);
    return e;
}

void enforceChecks(Node* prog, const std::string& file, const CheckOptions& opt) {
    auto v = checkProgram(prog, file, opt);
    if (v.empty()) return;
    SyntaxError e = toError(v[0], file);
    for (size_t i = 1; i < v.size(); i++) e.more.push_back(toError(v[i], file));
    throw e;
}

std::string SyntaxError::report() const {
    std::string o = file + ":" + std::to_string(line) + ":" + std::to_string(col) + ": " + tr(kind.empty() ? "błąd składni" : kind) + ": " + tr(what());
    for (auto& e : more) o += "\n" + e.report();
    return o;
}

// ======================================================================= axiom check / axiom needs
namespace {
size_t offsetOf(const std::string& src, int line, int col) {      // kolumna w znakach
    size_t p = 0;
    for (int l = 1; l < line; l++) { p = src.find('\n', p); if (p == std::string::npos) return p; p++; }
    for (int c = 1; c < col && p < src.size(); c++) { p++; while (p < src.size() && ((unsigned char)src[p] & 0xC0) == 0x80) p++; }
    return p;
}

// Dopisuje brakujące `needs` i `mut`. Jedna deklaracja pociąga kolejne (u wywołujących), więc do skutku.
} // namespace

int addMissingMarks(std::string& src, const std::string& file) {
    Node* prog = parseSource(src, file);
    std::map<FuncDecl*, uint8_t> needs;
    std::set<Param*> muts;
    for (int round = 0; round < 1000; round++) {
        bool any = false;
        for (auto& i : checkProgram(prog, file)) {
            if (i.fn && (i.needs & ~i.fn->needs)) { needs[i.fn] |= i.needs & ~i.fn->needs; i.fn->needs |= i.needs; any = true; }
            if (i.param && i.param->line && i.param->mode == ParamMode::Read) { muts.insert(i.param); i.param->mode = ParamMode::Mut; any = true; }
        }
        if (!any) break;
    }
    std::map<size_t, std::string> edits;
    for (auto& [f, m] : needs) {
        size_t p = f->needsLine ? offsetOf(src, f->needsLine, f->needsCol) : std::string::npos;
        if (p == std::string::npos) continue;
        std::string& e = edits[p];                        // akcesory właściwości mają wspólną klauzulę
        if (!e.empty()) continue;
        if (f->hasNeeds) e = needNames(m) + ", ";
        else e = std::string(p > 0 && src[p - 1] != ' ' ? " " : "") + "needs " + needNames(m) + (src[p] == ';' ? "" : " ");
    }
    for (Param* p : muts) edits[offsetOf(src, p->line, p->col)] = "mut ";
    for (auto it = edits.rbegin(); it != edits.rend(); ++it) if (it->first != std::string::npos) src.insert(it->first, it->second);
    return (int)edits.size();
}

int toolCheck(const std::vector<std::string>& args) {
    bool fix = false;
    std::vector<std::string> paths;
    for (auto& a : args) if (a == "--fix") fix = true; else paths.push_back(a);
    if (paths.empty()) { std::fprintf(stderr, "%s\n", L("użycie: axiom check [--fix] <plik.ax|katalog...>", "usage: axiom check [--fix] <file.ax|dir...>")); return 2; }
    int rc = 0;
    std::vector<std::string> files;
    for (auto& p : paths) { auto v = collectAxFiles({p}, false); if (v.empty()) v.push_back(p); files.insert(files.end(), v.begin(), v.end()); }
    for (auto& f : files) {
        std::string src;
        if (!readAllFile(f, src)) { std::fprintf(stderr, "axiom: %s%s'\n", tr("nie można otworzyć pliku '").c_str(), f.c_str()); return 2; }
        try {
            if (fix) {
                int n = addMissingMarks(src, f);
                if (n) {
                    if (!writeAllFile(f, src)) { std::fprintf(stderr, "axiom: %s%s'\n", tr("nie można zapisać pliku '").c_str(), f.c_str()); return 2; }
                    std::printf("%s: %s %d\n", f.c_str(), L("poprawiono:", "fixed:"), n);
                    modCache().clear();
                }
            }
            enforceChecks(parseSource(src, f), f);
            std::printf("%s: %s\n", f.c_str(), tr("składnia poprawna").c_str());
        } catch (SyntaxError& se) {
            std::fflush(stdout);
            std::fprintf(stderr, "%s\n", se.report().c_str());
            rc = 1;
        }
    }
    return rc;
}

int toolNeeds(const std::vector<std::string>& args) {
    if (args.empty()) { std::fprintf(stderr, "%s\n", L("użycie: axiom needs <plik.ax|katalog...>", "usage: axiom needs <file.ax|dir...>")); return 2; }
    int rc = 0;
    for (auto& f : collectAxFiles(args, false)) {
        std::string src;
        if (!readAllFile(f, src)) { std::fprintf(stderr, "axiom: %s%s'\n", tr("nie można otworzyć pliku '").c_str(), f.c_str()); return 2; }
        try {
            Node* prog = parseSource(src, f);
            std::printf("%s\n", f.c_str());
            uint8_t all = 0;
            bool any = false;
            std::function<void(Node*, const std::string&)> go = [&](Node* n, const std::string& prefix) {
                if (!n) return;
                if (n->k == NK::FuncDef && n->fn->hasNeeds) {
                    std::printf("  %-32s %s\n", (prefix + n->fn->name).c_str(), needNames(n->fn->needs).c_str());
                    all |= n->fn->needs;
                    any = true;
                }
                std::string p = n->k == NK::FuncDef ? prefix + n->fn->name + "." : n->cls ? prefix + n->cls->name + "." : prefix;
                for (Node* x : {n->a, n->b, n->c, n->d}) go(x, p);
                for (Node* x : n->list) go(x, p);
                for (Node* x : n->list2) go(x, p);
                if (n->fn) go(n->fn->body, p);
                if (n->cls) go(n->cls->body, p);
            };
            go(prog, "");
            if (any) std::printf("  %s: %s\n", L("razem", "total"), needNames(all).c_str());
            else std::printf("  %s\n", L("(żadna funkcja nie deklaruje zależności)", "(no function declares dependencies)"));
            enforceChecks(prog, f);
        } catch (SyntaxError& se) {
            std::fflush(stdout);
            std::fprintf(stderr, "%s\n", se.report().c_str());
            rc = 1;
        }
    }
    return rc;
}

} // namespace ax
