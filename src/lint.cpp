// Axiom — linter (axiom lint [--fix] <plik.ax|katalog...>): ostrzeżenia o typowych błędach i złym stylu.
//   L001 nieużywany import (--fix: usuwa instrukcję, gdy stoi sama w linii)
//   L002 porównanie z none przez == / != (--fix: is none / is not none)
//   L003 porównanie z true / false przez == / !=
//   L004 kod nieosiągalny po return / raise / break / continue
//   L005 zmienna lokalna przypisana, ale nieużywana (funkcje `fun`)
//   L006 nazwa przesłania funkcję lub typ wbudowany (list, str, len...)
//   L007 except bez typu z samym `pass` — błędy są połykane po cichu
//   L008 powtórzony klucz w literale słownika
//   L009 przypisanie zmiennej do samej siebie
#include "interp.h"
#include "check.h"
#include "parser.h"
#include "lexer.h"
#include "tools.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <set>

namespace ax {

namespace {

struct Warn { int line, col; std::string code, msg; };

struct Linter {
    std::vector<Warn> out;
    std::set<int> loads;                    // nazwy czytane w całym module
    std::set<std::string> typeNames;        // nazwy użyte w adnotacjach typów
    std::set<std::pair<int, int>> reportedShadow;
    std::set<Node*> classFields;             // deklaracje pól w ciałach klas (nie przesłaniają nazw)

    void warn(Node* n, const char* code, const std::string& msg) { out.push_back({n ? n->line : 0, n ? n->col : 0, code, msg}); }
    void warnAt(int line, int col, const char* code, const std::string& msg) { out.push_back({line, col, code, msg}); }

    static const std::set<std::string>& builtinNames() {
        static const std::set<std::string> s = {"list", "dict", "str", "int", "float", "set", "tuple", "bool", "len", "print", "sum",
                                                "min", "max", "type", "id", "input", "range", "map", "filter", "sorted", "abs",
                                                "round", "open", "iter", "next", "hash", "format", "object", "bytes", "any", "all"};
        return s;
    }
    void shadow(Node* at, int name, int scope) {
        if (name < 0 || !builtinNames().count(nameOf(name))) return;
        if (!reportedShadow.insert({scope, name}).second) return;
        warn(at, "L006", "nazwa '" + nameOf(name) + "' przesłania wbudowaną funkcję/typ — wybierz inną nazwę");
    }

    void types(TypeNode* t) {
        if (!t) return;
        typeNames.insert(t->name);
        for (auto* a : t->args) types(a);
        for (auto* a : t->alts) types(a);
    }

    // ---- przejście ogólne: zbiera odczyty nazw i sprawdza reguły lokalne
    void loadsIn(Node* n, std::set<int>& into) {
        if (!n) return;
        if (n->k == NK::Name) into.insert(n->name);
        if (n->k == NK::AugAssign && n->a && n->a->k == NK::Name) into.insert(n->a->name);
        for (Node* c : {n->a, n->b, n->c, n->d}) loadsIn(c, into);
        for (Node* c : n->list) loadsIn(c, into);
        for (Node* c : n->list2) loadsIn(c, into);
        if (n->fn) {
            loadsIn(n->fn->body, into);
            for (auto* d : n->fn->decorators) loadsIn(d, into);
            for (auto& p : n->fn->params) loadsIn(p.deflt, into);
        }
        if (n->cls) {
            loadsIn(n->cls->body, into);
            for (auto* b : n->cls->bases) loadsIn(b, into);
            for (auto* d : n->cls->decorators) loadsIn(d, into);
        }
        // nazwy przypisywane nie są odczytami: wyjątek dla celów Assign (dodane wyżej jako Name) — poprawiane w storesOf
    }

    // cele przypisania (nazwy zapisywane)
    void targets(Node* t, std::vector<Node*>& names) {
        if (!t) return;
        if (t->k == NK::Name) names.push_back(t);
        else if (t->k == NK::Tuple || t->k == NK::List || t->k == NK::Starred) {
            if (t->k == NK::Starred) targets(t->a, names);
            for (Node* x : t->list) targets(x, names);
        }
    }

    void checkNode(Node* n, int scope) {
        if (!n) return;
        if (n->type) types(n->type);
        switch (n->k) {
            case NK::Block: {
                for (size_t i = 0; i + 1 < n->list.size(); i++) {
                    Node* s = n->list[i];
                    if (s && (s->k == NK::Return || s->k == NK::Raise || s->k == NK::Break || s->k == NK::Continue)) {
                        Node* nx = n->list[i + 1];
                        if (nx && nx->k != NK::FuncDef && nx->k != NK::ClassDef)
                            warn(nx, "L004", "kod nieosiągalny (po instrukcji '" +
                                 std::string(s->k == NK::Return ? "return" : s->k == NK::Raise ? "raise" : s->k == NK::Break ? "break" : "continue") + "')");
                        break;
                    }
                }
                break;
            }
            case NK::Compare: {
                for (size_t i = 0; i < n->names.size() && i + 1 < n->list.size(); i++) {
                    int op = n->names[i];
                    if (op != OP_EQ && op != OP_NE) continue;
                    Node *l = n->list[i], *r = n->list[i + 1];
                    auto is = [](Node* x, NK k) { return x && x->k == k; };
                    if (is(l, NK::None) || is(r, NK::None))
                        warn(n, "L002", std::string("porównanie z none przez '") + (op == OP_EQ ? "==" : "!=") + "' — użyj '" + (op == OP_EQ ? "is none" : "is not none") + "'");
                    else if (is(l, NK::True) || is(r, NK::True) || is(l, NK::False) || is(r, NK::False))
                        warn(n, "L003", std::string("porównanie z true/false przez '") + (op == OP_EQ ? "==" : "!=") + "' — zwykle wystarczy 'if x' / 'if not x'");
                }
                break;
            }
            case NK::Try:
                for (Node* h : n->list) {
                    if (h && !h->a && h->b && h->b->list.size() == 1 && h->b->list[0] && h->b->list[0]->k == NK::Pass)
                        warn(h, "L007", "'except' bez typu z samym 'pass' połyka wszystkie błędy — podaj typ wyjątku albo obsłuż go");
                }
                break;
            case NK::Dict: {
                std::map<std::string, int> seen;
                for (Node* k : n->list) {
                    if (!k) continue;
                    std::string key;
                    if (k->k == NK::Str) key = "s:" + k->s;
                    else if (k->k == NK::Int) key = "i:" + std::to_string(k->ival);
                    else continue;
                    if (seen[key]++ == 1) warn(k, "L008", "powtórzony klucz w literale słownika — wcześniejsza wartość zostanie nadpisana");
                }
                break;
            }
            case NK::Assign:
                if (n->list.size() == 1 && n->list[0] && n->list[0]->k == NK::Name && n->a && n->a->k == NK::Name && n->a->name == n->list[0]->name)
                    warn(n, "L009", "przypisanie zmiennej '" + nameOf(n->a->name) + "' do samej siebie");
                for (Node* t : n->list) { std::vector<Node*> names; targets(t, names); for (Node* x : names) shadow(x, x->name, scope); }
                break;
            case NK::Decl:
                types(n->type);
                if (!n->flag && !classFields.count(n)) shadow(n, n->name, scope);
                break;
            case NK::FuncDef:
            case NK::Lambda: {
                FuncDecl* fd = n->fn;
                if (!fd) break;
                types(fd->ret);
                for (auto& p : fd->params) {
                    types(p.type);
                }
                if (n->k == NK::FuncDef && !fd->isMethod && fd->extendType.empty() && fd->body && !fd->exprBody) unusedLocals(fd);
                break;
            }
            default: break;
        }
        int sc = n->fn ? (int)(intptr_t)n->fn : scope;
        for (Node* c : {n->a, n->b, n->c, n->d}) checkNode(c, sc);
        for (Node* c : n->list) checkNode(c, sc);
        for (Node* c : n->list2) checkNode(c, sc);
        if (n->fn) { checkNode(n->fn->body, sc); for (auto* d : n->fn->decorators) checkNode(d, sc); for (auto& p : n->fn->params) checkNode(p.deflt, sc); }
        if (n->cls) {
            if (n->cls->body) for (Node* m : n->cls->body->list) if (m && m->k == NK::Decl) classFields.insert(m);
            checkNode(n->cls->body, sc);
            for (auto* b : n->cls->bases) checkNode(b, sc);
        }
    }

    // L005: zmienne przypisane w funkcji (poza funkcjami zagnieżdżonymi), których nikt nie czyta
    void storesIn(Node* n, std::map<int, Node*>& stores, std::set<Node*>& storeNodes) {
        if (!n) return;
        if (n->k == NK::FuncDef || n->k == NK::ClassDef) return;   // osobny zasięg
        if (n->k == NK::Assign) {
            for (Node* t : n->list) {
                std::vector<Node*> names;
                targets(t, names);
                for (Node* x : names) { if (!stores.count(x->name)) stores[x->name] = x; storeNodes.insert(x); }
            }
        }
        if (n->k == NK::Decl && !n->flag && n->a) { if (!stores.count(n->name)) stores[n->name] = n; }
        for (Node* c : {n->a, n->b, n->c, n->d}) storesIn(c, stores, storeNodes);
        for (Node* c : n->list) storesIn(c, stores, storeNodes);
        for (Node* c : n->list2) storesIn(c, stores, storeNodes);
    }
    void readsIn(Node* n, std::set<int>& reads, const std::set<Node*>& storeNodes) {
        if (!n) return;
        if (n->k == NK::Name && !storeNodes.count(n)) reads.insert(n->name);
        if (n->k == NK::AugAssign && n->a && n->a->k == NK::Name) reads.insert(n->a->name);
        for (Node* c : {n->a, n->b, n->c, n->d}) readsIn(c, reads, storeNodes);
        for (Node* c : n->list) readsIn(c, reads, storeNodes);
        for (Node* c : n->list2) readsIn(c, reads, storeNodes);
        if (n->fn) { readsIn(n->fn->body, reads, storeNodes); for (auto& p : n->fn->params) readsIn(p.deflt, reads, storeNodes); }
        if (n->cls) readsIn(n->cls->body, reads, storeNodes);
    }
    void unusedLocals(FuncDecl* fd) {
        std::map<int, Node*> stores;
        std::set<Node*> storeNodes;
        storesIn(fd->body, stores, storeNodes);
        std::set<int> reads;
        readsIn(fd->body, reads, storeNodes);
        std::set<int> params;
        for (auto& p : fd->params) params.insert(p.name);
        for (auto& [name, at] : stores) {
            std::string nm = nameOf(name);
            if (nm.empty() || nm[0] == '_' || reads.count(name) || params.count(name) || fd->globals.count(name) || fd->nonlocals.count(name)) continue;
            warn(at, "L005", "zmienna '" + nm + "' jest przypisana, ale nigdy nie użyta (jeśli celowo — nazwij ją '_" + nm + "')");
        }
    }

    // L001: nieużywane importy na poziomie modułu
    void imports(Node* prog, std::vector<std::pair<Node*, int>>& unused) {
        std::set<int> allReads;
        std::set<Node*> none;
        readsIn(prog, allReads, none);
        auto used = [&](int name) { return allReads.count(name) || typeNames.count(nameOf(name)); };
        std::function<void(Node*)> scan = [&](Node* s) {
            if (!s) return;
            if (s->k == NK::Block && !s->list.empty() && (s->list[0]->k == NK::Import || s->list[0]->k == NK::ImportFrom)) { for (Node* x : s->list) scan(x); return; }   // import a, b
            if (s->k == NK::Import && !s->flag) {
                int bound = s->name >= 0 ? s->name : intern(s->s.substr(0, s->s.find('.')));
                if (!used(bound)) unused.push_back({s, bound});
            } else if (s->k == NK::ImportFrom && !s->flag) {
                for (size_t i = 0; i + 1 < s->names.size(); i += 2)
                    if (!used(s->names[i + 1])) unused.push_back({s, s->names[i + 1]});
            }
        };
        for (Node* s : prog->list) scan(s);
    }
};

// pozycja bajtowa (linia, kolumna liczona w znakach UTF-8) w tekście
size_t byteOffset(const std::string& src, const std::vector<size_t>& lineStart, int line, int col) {
    if (line < 1 || (size_t)line > lineStart.size()) return std::string::npos;
    size_t p = lineStart[(size_t)line - 1];
    for (int c = 1; c < col && p < src.size() && src[p] != '\n'; ) {
        p++;
        while (p < src.size() && ((unsigned char)src[p] & 0xC0) == 0x80) p++;
        c++;
    }
    return p;
}

} // namespace

std::vector<LintMsg> lintSource(const std::string& src, const std::string& file) {
    Node* prog = parseSource(src, file);
    Linter lt;
    lt.checkNode(prog, 0);
    std::vector<std::pair<Node*, int>> unusedImp;
    lt.imports(prog, unusedImp);
    for (auto& [n, name] : unusedImp) lt.warn(n, "L001", "import '" + nameOf(name) + "' nie jest używany");
    std::vector<LintMsg> out;
    for (auto& w : lt.out) out.push_back({w.line, w.col, w.code, tr(w.msg)});
    clearCheckCache();
    for (auto& i : checkProgram(prog, file))        // błędy (nie ostrzeżenia): kod spoza L...
        out.push_back({i.line, i.col, i.kind == CheckKind::Gpu ? "gpu" : i.kind == CheckKind::Ownership ? "ownership" : "needs", tr(i.msg)});
    return out;
}

int toolLint(const std::vector<std::string>& args) {
    bool fix = false;
    std::vector<std::string> paths;
    std::set<std::string> disabled;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--fix") fix = true;
        else if (args[i] == "--ignore" && i + 1 < args.size()) {
            std::string v = args[++i];
            size_t st = 0;
            while (st <= v.size()) { size_t e = v.find(',', st); disabled.insert(v.substr(st, e == std::string::npos ? std::string::npos : e - st)); if (e == std::string::npos) break; st = e + 1; }
        } else paths.push_back(args[i]);
    }
    if (paths.empty()) {
        std::fprintf(stderr, "%s\n", L("użycie: axiom lint [--fix] [--ignore L003,L006] <plik.ax|katalog...>", "usage: axiom lint [--fix] [--ignore L003,L006] <file.ax|dir...>"));
        return 2;
    }
    int total = 0, fixedTotal = 0, errors = 0;
    for (auto& f : collectAxFiles(paths, false)) {
        std::string src;
        if (!readAllFile(f, src)) { std::fprintf(stderr, "axiom lint: %s%s'\n", tr("nie można otworzyć pliku '").c_str(), f.c_str()); errors++; continue; }
        std::vector<Warn> ws;
        std::vector<std::pair<Node*, int>> unusedImp;
        auto analyze = [&]() -> bool {
            Node* prog;
            try { prog = parseSource(src, f); }
            catch (SyntaxError& se) {
                std::printf("%s\n", se.report().c_str());
                return false;
            }
            Linter lt;
            lt.checkNode(prog, 0);
            unusedImp.clear();
            lt.imports(prog, unusedImp);
            for (auto& [n, name] : unusedImp) lt.warn(n, "L001", "import '" + nameOf(name) + "' nie jest używany");
            ws.clear();
            for (auto& w : lt.out) if (!disabled.count(w.code)) ws.push_back(w);
            std::sort(ws.begin(), ws.end(), [](const Warn& a, const Warn& b) { return a.line != b.line ? a.line < b.line : a.col < b.col; });
            return true;
        };
        if (!analyze()) { errors++; continue; }

        int fixedHere = 0;
        if (fix) {
            std::vector<size_t> ls{0};
            for (size_t i = 0; i < src.size(); i++) if (src[i] == '\n') ls.push_back(i + 1);
            struct Edit { size_t pos, len; std::string with; };
            std::vector<Edit> edits;
            std::set<int> l002Lines, l001Lines;
            for (auto& w : ws) { if (w.code == "L002") l002Lines.insert(w.line); }
            // L002: tokeny `== none` / `!= none`
            if (!disabled.count("L002")) {
                std::vector<Token> toks;
                try { Lexer lx(src, f); toks = lx.run(); } catch (...) {}
                for (size_t i = 0; i + 1 < toks.size(); i++) {
                    const Token& a = toks[i];
                    const Token& b = toks[i + 1];
                    if (a.type == Tok::Op && (a.text == "==" || a.text == "!=") && b.type == Tok::Keyword && b.text == "none" && l002Lines.count(a.line)) {
                        size_t p = byteOffset(src, ls, a.line, a.col);
                        if (p != std::string::npos) edits.push_back({p, 2, a.text == "==" ? "is" : "is not"});
                    }
                }
            }
            // L001: usuwanie linii z jednym nieużywanym importem
            if (!disabled.count("L001")) {
                std::map<int, int> perLine;
                for (auto& [n, name] : unusedImp) perLine[n->line]++;
                for (auto& [n, name] : unusedImp) {
                    if (perLine[n->line] != 1 || n->k == NK::Block) continue;
                    if (n->k == NK::ImportFrom && n->names.size() != 2) continue;
                    size_t b = ls[(size_t)n->line - 1];
                    size_t e = src.find('\n', b);
                    std::string line = src.substr(b, e == std::string::npos ? std::string::npos : e - b);
                    std::string t = line;
                    while (!t.empty() && (t.back() == '\r' || t.back() == ' ' || t.back() == '\t')) t.pop_back();
                    size_t s0 = t.find_first_not_of(" \t");
                    if (s0 == std::string::npos) continue;
                    t = t.substr(s0);
                    if ((t.rfind("import ", 0) != 0 && t.rfind("from ", 0) != 0) || t.back() != ';' || std::count(t.begin(), t.end(), ';') != 1) continue;
                    edits.push_back({b, (e == std::string::npos ? src.size() : e + 1) - b, ""});
                    l001Lines.insert(n->line);
                }
            }
            std::sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.pos > b.pos; });
            for (auto& e : edits) src.replace(e.pos, e.len, e.with);
            if (!edits.empty()) {
                if (!writeAllFile(f, src)) { errors++; continue; }
                fixedHere = (int)edits.size();
                if (!analyze()) { errors++; continue; }   // numery linii po poprawkach
            }
        }
        for (auto& w : ws) std::printf("%s:%d:%d: %s %s\n", f.c_str(), w.line, w.col, w.code.c_str(), tr(w.msg).c_str());
        if (fixedHere) std::printf("%s: %s %d\n", f.c_str(), L("poprawiono:", "fixed:"), fixedHere);
        total += (int)ws.size();
        fixedTotal += fixedHere;
    }
    if (total == 0 && errors == 0) std::printf("%s\n", L("Brak ostrzeżeń.", "No warnings."));
    else std::printf("%s: %d%s\n", L("Ostrzeżenia", "Warnings"), total, fixedTotal ? (std::string(L(", poprawiono: ", ", fixed: ")) + std::to_string(fixedTotal)).c_str() : "");
    std::fflush(stdout);
    return total || errors ? 1 : 0;
}

} // namespace ax
