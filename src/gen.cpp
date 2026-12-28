// Axiom — generatory bez włókien. Ciało, w którym `yield` jest osobną instrukcją (także w if / while / for),
// wykonuje się z jawnym stosem instrukcji, więc zawieszenie to zwykły powrót z funkcji. Pozostałe generatory
// (yield w środku wyrażenia, w try, with, match lub obok defer) działają na włóknie — patrz callFunctionE.
#include "fast.h"
#include <algorithm>

namespace ax {

namespace {

bool yields(Node* n) {
    if (!n) return false;
    if (n->yields) return n->yields == 2;
    bool y = n->k == NK::Yield;
    for (Node* c : {n->a, n->b, n->c, n->d}) y = y || yields(c);
    for (Node* c : n->list) y = y || yields(c);
    for (Node* c : n->list2) y = y || yields(c);
    n->yields = y ? 2 : 1;
    return y;
}

bool plainYield(Node* e) { return e && e->k == NK::Yield && !yields(e->a); }

bool supported(Node* s) {      // instrukcja, którą umie wykonać genRun
    if (!yields(s)) return true;
    auto block = [](Node* b) { return !b || (b->k == NK::Block && std::all_of(b->list.begin(), b->list.end(), supported)); };
    switch (s->k) {
        case NK::ExprStmt: return plainYield(s->a);
        case NK::Assign: return s->list.size() == 1 && !yields(s->list[0]) && plainYield(s->a) && !s->a->flag;
        case NK::Block: return !s->flag2 && s->flag && block(s);
        case NK::If:
            for (Node* c : s->list) if (yields(c)) return false;
            for (Node* b : s->list2) if (!block(b)) return false;
            return block(s->c);
        case NK::While: return !yields(s->a) && block(s->b) && block(s->c);
        case NK::For: return !yields(s->a) && !yields(s->b) && block(s->c) && block(s->d);
        default: return false;
    }
}

} // namespace

bool genSupported(FuncDecl* d) {
    if (d->genSteps == 0) {
        d->genPlain = d->typeParams.empty() && !d->isAsync;
        std::unordered_set<int> seen;
        for (auto& p : d->params) if (p.kind != ParamKind::Normal || p.kwOnly || !seen.insert(p.name).second) d->genPlain = false;
        d->genSteps = !d->exprBody && d->body->k == NK::Block && !hasDefer(d->body) &&
                      std::all_of(d->body->list.begin(), d->body->list.end(), supported) ? 1 : 2;
    }
    return d->genSteps == 1 && !g_debugHook;
}

// Przygotowuje przejście po wartości. Kolejność i chwila odczytu elementów są takie same jak w Interp::iterate.
void Interp::iterOpen(GenIter& s, Value v) {
    static const int it = intern("__iter__"), nx = intern("__next__");
    s.src = std::move(v);
    s.i = 0;
    s.next = false;
    while (isKind(s.src, Kind::Instance)) {
        auto* inst = as<InstanceObj>(s.src);
        if (!findInstanceMethod(inst, it)) {
            if (Value* b = backing(s.src)) { Value x = *b; s.src = x; continue; }
            if (findInstanceMethod(inst, nx)) { s.next = true; return; }
            break;
        }
        Args a;
        Value r = callMethod(s.src, it, a);
        s.src = r;
        if (isKind(r, Kind::Instance) && findInstanceMethod(as<InstanceObj>(r), nx)) { s.next = true; return; }
    }
    const Kind k = s.src.isObj() ? s.src.o->kind : Kind::Instance;
    if (k == Kind::List || k == Kind::Range || k == Kind::Generator) return;
    s.src = mkTuple(toVector(s.src));      // iterate też pracuje na kopii (pliki zostają odczytane w całości)
}

int Interp::iterStep(GenIter& s, Value& out) {
    if (s.next) return iterNext(s.src, out) ? 1 : 0;
    switch (s.src.o->kind) {
        case Kind::Generator: return genNextE(as<GeneratorObj>(s.src), Value(), out);
        case Kind::Range: {
            auto* r = as<RangeObj>(s.src);
            if (s.i >= r->length()) return 0;
            out = Value::integer(r->start + s.i++ * r->step);
            return 1;
        }
        default: {
            auto& items = s.src.o->kind == Kind::List ? as<ListObj>(s.src)->items : as<TupleObj>(s.src)->items;
            if ((size_t)s.i >= items.size()) return 0;
            out = items[(size_t)s.i++];
            return 1;
        }
    }
}

void Interp::genStart(GeneratorObj* g, const Ptr<FunctionObj>& f, const EnvRef& env, const Value& self) {
    g->fn = f;
    g->self = self;
    g->env = env;
    g->startLine = curLine;
    g->startFile = curFile;
    g->steps.reserve(4);
    g->steps.push_back(GenStep{f->decl->body, env});
}

// Wykonuje ciało do następnego yield: 1 = wartość w out, 0 = koniec, -1 = wyjątek w pending.
int Interp::genRun(GeneratorObj* g, const Value& sent, Value& out) {
    auto& st = g->steps;
    if (g->resume) {      // x = yield v: wartość z send() trafia do celu po wznowieniu
        Node* t = g->resume->list[0];
        g->resume = nullptr;
        assignTarget(t, sent, st.back().env);
    }
    auto enter = [&](Node* blk, const EnvRef& env) {      // blok z własnym zasięgiem, jeśli coś w nim zdefiniuje
        st.push_back(GenStep{blk, needsScope(blk, env.get()) ? newEnv(env) : env});
    };
    while (!st.empty()) {
        GenStep& top = st.back();
        Node* n = top.node;
        if (n->k == NK::Block) {
            if (top.i >= n->list.size()) { st.pop_back(); continue; }
            Node* s = n->list[top.i++];
            if (s->yields != 2) {
                Sig r = exec(s, top.env);
                if (r == Sig::None) continue;
                if (r == Sig::Raise) return -1;
                if (r == Sig::Return) { retVal = Value(); return 0; }
                for (;; st.pop_back()) {      // break / continue: szukamy pętli
                    if (st.empty()) raise("SyntaxError", "'break'/'continue' poza pętlą");
                    Node* l = st.back().node;
                    if (l->k != NK::Block && l->k != NK::Yield && (sigLabel < 0 || sigLabel == l->name)) break;
                }
                sigLabel = -1;
                if (r == Sig::Break) st.pop_back();
                continue;
            }
            const EnvRef env = top.env;       // dalej stos może się przenieść w pamięci
            curLine = s->line;
            if (coverage) coverageHit(*this, env->file, s->line);
            switch (s->k) {
                case NK::ExprStmt: case NK::Assign: {
                    Node* y = s->a;
                    Value v = y->a ? evalE(y->a, env) : Value();
                    if (v.isErr()) return -1;
                    if (y->flag) {            // yield from
                        GenStep f{y, env};
                        iterOpen(f.it, std::move(v));
                        st.push_back(std::move(f));
                        break;
                    }
                    if (s->k == NK::Assign) g->resume = s;
                    out = std::move(v);
                    return 1;
                }
                case NK::If: {
                    Node* blk = s->c;
                    for (size_t i = 0; i < s->list.size(); i++) {
                        Value c = evalE(s->list[i], env);
                        if (c.isErr()) return -1;
                        if (truthy(c)) { blk = s->list2[i]; break; }
                    }
                    if (blk) enter(blk, env);
                    break;
                }
                case NK::Block: enter(s, env); break;
                case NK::While: st.push_back(GenStep{s, env}); break;
                default: {                    // for
                    Value v = evalE(s->b, env);
                    if (v.isErr()) return -1;
                    GenStep f{s, env};
                    iterOpen(f.it, std::move(v));
                    st.push_back(std::move(f));
                }
            }
            continue;
        }
        if (n->k == NK::Yield) {
            int r = iterStep(top.it, out);
            if (r) return r;
            st.pop_back();
            continue;
        }
        // kolejny obieg pętli; zasięg obiegu jest używany ponownie, jeśli nikt go nie przechwycił
        auto scope = [&]() {
            if (!top.body || top.body->rc != 1) top.body = newEnv(top.env);
            else top.body->clearVars();
        };
        Node* other = nullptr;
        if (n->k == NK::While) {
            curLine = n->line;
            Value c = evalE(n->a, top.env);
            if (c.isErr()) return -1;
            if (truthy(c)) {
                EnvRef be = top.env;
                if (needsScope(n->b, be.get())) { scope(); be = top.body; }
                st.push_back(GenStep{n->b, be});
                continue;
            }
            other = n->c;
        } else {
            Value x;
            int r = iterStep(top.it, x);
            if (r < 0) return r;
            if (r) {
                scope();
                if (n->a->k == NK::Name) top.body->add(n->a->name, std::move(x));
                else assignTarget(n->a, x, top.body, true);
                EnvRef be = top.body;
                st.push_back(GenStep{n->c, be});
                continue;
            }
            other = n->d;
        }
        const EnvRef env = top.env;
        st.pop_back();
        if (other) enter(other, env);
    }
    return 0;
}

int Interp::genStep(GeneratorObj* g, const Value& sent, Value& out) {
    const int sl = curLine;
    const std::string* sf = curFile;
    const size_t base = frames.size();
    frames.push_back(Frame{g->fn.get(), g->self, g->startLine, g->startFile});
    curFile = g->env->file;
    g->running = true;
    int r;
    auto leave = [&]() {
        g->running = false;
        while (frames.size() > base) frames.pop_back();
        curLine = sl;
        curFile = sf;
    };
    try {
        checkRecursion();
        r = genRun(g, sent, out);
    } catch (AxThrow& ex) {
        pending = ex.exc;
        r = -1;
    } catch (...) {
        g->finished = true;
        leave();
        throw;
    }
    leave();
    if (r <= 0) { g->finished = true; g->steps.clear(); g->env = nullptr; }
    return r;
}

} // namespace ax
