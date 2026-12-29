// Axiom — interpreter: wykonywanie instrukcji, wyrażenia, wywołania, klasy, moduły.
#include "vm.h"
#include "check.h"
#include "parser.h"
#include "tools.h"
#include <cmath>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <climits>
#include <chrono>

namespace ax {

Interp* g_interp = nullptr;

static int N(const char* s) { return intern(s); }

Interp::Interp() {
    g_interp = this;
    installBuiltins();
}

void Interp::checkRecursion() {
    if (frames.size() > 3000) raise("RecursionError", "przekroczono maksymalną głębokość rekurencji (3000)");
}

// ======================================================================= wyjątki
std::string Interp::location() const {
    return (curFile ? *curFile : std::string("<?>")) + ":" + std::to_string(curLine);
}

Value Interp::makeException(ClassObj* c, const std::string& msg) {
    static const int args = N("args"), message = N("message");
    auto inst = makeObj<InstanceObj>(c, Ref(c));
    Value m = mkStr(msg);
    inst->fields.reserve(2);
    inst->fields.emplace_back(args, mkTuple({m}));
    inst->fields.emplace_back(message, std::move(m));
    return Value::obj(inst);
}

void Interp::addTrace(const Value& exc, const std::string* file, int line, const FuncDecl* fn) {
    if (isKind(exc, Kind::Instance)) as<InstanceObj>(exc)->traceback.push_back(TraceLine{file, line, fn});
}

bool Interp::asAttribute(const Value& dec, Value& out) {
    static ClassObj* attrCls = nullptr;
    if (!attrCls) { auto it = classes.find("Attribute"); if (it == classes.end()) return false; attrCls = it->second; }
    if (isKind(dec, Kind::Instance) && as<InstanceObj>(dec)->cls->isSubclassOf(attrCls)) { out = dec; return true; }
    if (isKind(dec, Kind::Class) && as<ClassObj>(dec)->isSubclassOf(attrCls) && as<ClassObj>(dec) != attrCls) { Args a; out = call(dec, a); return true; }
    return false;
}

void Interp::notifyRaise(const Value& exc) {
    if (!g_raiseHook) return;
    RaiseHook h = g_raiseHook;
    g_raiseHook = nullptr;   // bez ponownego wejścia (np. wyjątek podczas obliczania wyrażenia w debugerze)
    try { h(exc, tryDepth == 0); } catch (...) { g_raiseHook = h; throw; }
    g_raiseHook = h;
}

Value Interp::fail(const char* clsName, const std::string& msg) {
    auto it = classes.find(clsName);
    ClassObj* c = it != classes.end() ? it->second : cls("RuntimeError");
    Value e = makeException(c, tr(msg));
    addTrace(e, curFile, curLine);
    if (g_raiseHook) notifyRaise(e);
    return failWith(std::move(e));
}

void Interp::throwPending() {
    AxThrow t{std::move(pending)};
    pending = Value();
    throw t;
}

void Interp::raise(const char* clsName, const std::string& msg) {
    (void)fail(clsName, msg);
    throwPending();
}

void Interp::raiseValue(Value exc) {
    (void)failValue(std::move(exc));
    throwPending();
}

Value Interp::failValue(Value exc) {
    if (isKind(exc, Kind::Class)) {
        Args a;
        exc = callE(exc, a);
        if (exc.isErr()) return exc;
    }
    static ClassObj* base = cls("BaseException");
    if (!isKind(exc, Kind::Instance) || !as<InstanceObj>(exc)->cls->isSubclassOf(base))
        return fail("TypeError", "można zgłaszać tylko wyjątki (pochodne BaseException)");
    as<InstanceObj>(exc)->traceback.clear();
    addTrace(exc, curFile, curLine);
    if (g_raiseHook) notifyRaise(exc);
    return failWith(std::move(exc));
}

std::string Interp::formatException(const Value& exc) {
    std::string out;
    if (isKind(exc, Kind::Instance)) {
        auto* inst = as<InstanceObj>(exc);
        static int cause = N("__cause__");
        if (Value* c = inst->field(cause)) {
            if (!c->isNone()) out += formatException(*c) + "\n" + tr("Powyższy wyjątek był bezpośrednią przyczyną następującego:") + "\n\n";
        }
        out += tr("Ślad wywołań (najnowsze na końcu):") + "\n";
        for (auto it = inst->traceback.rbegin(); it != inst->traceback.rend(); ++it) {
            std::string l = (it->file ? *it->file : std::string("<?>")) + ":" + std::to_string(it->line);
            if (it->fn) l += " (wywołanie " + it->fn->name + ")";
            out += "  " + tr(l) + "\n";
        }
        std::string m = str(exc);
        out += inst->cls->name + (m.empty() ? "" : ": " + m);
        return out;
    }
    return repr(exc);
}

// ======================================================================= typy wartości
ClassObj* Interp::typeOf(const Value& v) {
    switch (v.t) {
        case Value::T::None: return cls("NoneType");
        case Value::T::Bool: return cls("bool");
        case Value::T::Int: return cls("int");
        case Value::T::Float: return cls("float");
        default: break;
    }
    switch (v.o->kind) {
        case Kind::Str: return cls("str");
        case Kind::List: return cls("list");
        case Kind::Tuple: return cls("tuple");
        case Kind::Dict: return cls("dict");
        case Kind::Set: return cls("set");
        case Kind::Range: return cls("range");
        case Kind::Complex: return cls("complex");
        case Kind::BigInt: return cls("int");
        case Kind::Generator: return cls("generator");
        case Kind::Bytes: return cls("bytes");
        case Kind::Matrix: return cls("Matrix");
        case Kind::Slice: return cls("slice");
        case Kind::Function: case Kind::Builtin: case Kind::BoundMethod: return cls("function");
        case Kind::Class: return cls("type");
        case Kind::Instance: return as<InstanceObj>(v)->cls;
        case Kind::Module: return cls("module");
        case Kind::Query: case Kind::Thunk: return cls("Query");
        case Kind::Task: return cls("Task");
        case Kind::File: return cls("file");
        case Kind::Group: return cls("Group");
        case Kind::TypeAlias: return cls("type");
        default: return cls("object");
    }
}

bool Interp::isInstance(const Value& v, ClassObj* c) {
    if (c->name == "object" && c->flavor == ClassFlavor::Builtin) return true;
    if (c->genericBase && c->flavor == ClassFlavor::Builtin) {   // List<int>, Dict<K, V>, Set<T>
        auto& b = c->typeBindings;
        auto tagOk = [&](const TagRef& tag, const Value& binding) {
            return !tag || tag->canon == "any" || bindingCanon(binding) == "any" || tag->canon == bindingCanon(binding);
        };
        if (isKind(v, Kind::List) && c->genericBase == cls("list")) {
            auto* l = as<ListObj>(v);
            if (l->elem) return tagOk(l->elem, b[0].second);
            for (auto& x : l->items) if (!matchesBinding(x, b[0].second, nullptr)) return false;
            return true;
        }
        if (isKind(v, Kind::Set) && c->genericBase == cls("set")) {
            auto* st = as<SetObj>(v);
            if (st->elem) return tagOk(st->elem, b[0].second);
            bool ok = true;
            st->d.each([&](const Value& k, const Value&) { if (ok && !matchesBinding(k, b[0].second, nullptr)) ok = false; });
            return ok;
        }
        if (isKind(v, Kind::Dict) && c->genericBase == cls("dict")) {
            auto* d = as<DictObj>(v);
            if (d->keyT) return tagOk(d->keyT, b[0].second) && tagOk(d->valT, b[1].second);
            bool ok = true;
            d->each([&](const Value& k, const Value& x) {
                if (ok && (!matchesBinding(k, b[0].second, nullptr) || !matchesBinding(x, b[1].second, nullptr))) ok = false;
            });
            return ok;
        }
        return false;
    }
    if (c->flavor == ClassFlavor::Interface) {
        // jawna implementacja (class X(Interfejs)) albo typowanie strukturalne: obiekt ma wszystkie metody
        // abstrakcyjne interfejsu (metody z domyślną implementacją nie są wymagane)
        ClassObj* t = typeOf(v);
        if (t && t->isSubclassOf(c)) return true;
        for (int m : c->interfaceMethods) {
            auto it = c->attrs.find(m);
            bool abstract = it == c->attrs.end() || !isKind(it->second, Kind::Function) || as<FunctionObj>(it->second)->decl->noBody;
            if (!abstract) continue;
            Value tmp;
            if (!tryGetAttr(v, m, tmp)) return false;
        }
        return true;
    }
    ClassObj* t = typeOf(v);
    if (t == c) return true;
    if (c == cls("int") && v.isBool()) return true;
    if (c == cls("float") && false) return true;
    return t->isSubclassOf(c);
}

// ======================================================================= zmienne
Value Interp::lookup(int name, const EnvRef& env, Node* at) {
    for (Env* e = env.get(); e; e = e->parent.get()) {
        if (Var* v = e->find(name)) {
            // ciało klasy (zasięg funkcji statycznych): bieżąca wartość atrybutu klasy (pola statyczne)
            if (e->classBody && e->classBody->staticNames.count(name)) {
                auto it = e->classBody->attrs.find(name);
                if (it != e->classBody->attrs.end()) return it->second;
            }
            return v->v;
        }
        if (e->boundary && e->fn && e->fn->isMethod) {     // pole / metoda obiektu this (jak w C#)
            Value m;
            if (thisMember(e, name, m)) return m;
        }
    }
    if (at) curLine = at->line;
    raise("NameError", "nazwa '" + nameOf(name) + "' nie jest zdefiniowana");
}

void Interp::assignName(int name, Value v, const EnvRef& env) {
    Env* e = env.get();
    while (e) {
        if (Var* var = e->find(name)) {
            if (var->isConst) raise("TypeError", "nie można przypisać do stałej '" + nameOf(name) + "'");
            if (var->type) {
                EnvRef holder = env;
                v = coerce(v, var->type, holder, nameOf(name).c_str());
            }
            var->v = std::move(v);
            return;
        }
        if (e->boundary) {
            if (e->fn && e->fn->globals.count(name)) {
                Env* m = e;
                while (m->parent && m->parent->parent) m = m->parent.get();  // moduł (rodzic: builtins)
                if (e->module && e->module->env) m = e->module->env.get();
                if (Var* var = m->find(name)) { var->v = std::move(v); return; }
                m->define(name, std::move(v));
                return;
            }
            if (e->fn && e->fn->nonlocals.count(name)) {
                for (Env* q = e->parent.get(); q; q = q->parent.get()) {
                    if (Var* var = q->find(name)) { var->v = std::move(v); return; }
                }
                raise("NameError", "brak zmiennej nonlocal '" + nameOf(name) + "'");
            }
            if (e->fn && e->fn->isMethod) {
                if (assignThisField(e, name, v)) return;   // x = ... -> this.x
                warnFieldTypo(e, name);
                break;
            }
            // lambda / funkcja zagnieżdżona w metodzie: x = ... trafia do pola obiektu this metody
            // (jak w C#), chyba że po drodze istnieje zmienna o tej nazwie
            for (Env* q = e->parent.get(); q; q = q->parent.get()) {
                if (q->find(name)) {
                    if (q->classBody && setStatic(q->classBody, name, v)) return;   // pole statyczne z fun
                    break;
                }
                if (!q->boundary) continue;
                if (!q->fn) break;                                  // moduł / ciało klasy
                if (q->fn->isMethod) { if (assignThisField(q, name, v)) return; break; }
            }
            break;
        }
        e = e->parent.get();
    }
    env->define(name, std::move(v));
}

void Interp::assignNameAt(Node* at, Value v, const EnvRef& env) {
    for (Env* e = env.get(); e; e = e->parent.get()) {
        if (Var* var = e->find(at->name, at->hint)) {
            if (var->isConst || (var->type && !coerceFast(v, var->type))) break;
            var->v = std::move(v);
            return;
        }
        if (!e->boundary) continue;
        if (e->fn && e->fn->isMethod && e->fn->globals.empty() && e->fn->nonlocals.empty()) {   // x = ... -> this.x
            static const int thisId = intern("this");
            Var* tv = e->find(thisId);
            if (tv && isKind(tv->v, Kind::Instance) && setFieldFast(*this, as<InstanceObj>(tv->v), at->name, v)) return;
            break;
        }
        // nowa zmienna lokalna w zwykłej funkcji modułu (bez global / nonlocal i niejawnego this) albo w module
        Env* p = e->parent.get();
        if (!e->classBody && (e->fn ? !e->fn->isMethod && e->fn->globals.empty() && e->fn->nonlocals.empty() &&
                                      p && p->boundary && !p->fn && !p->classBody
                                    : e->module != nullptr)) {
            env->add(at->name, std::move(v));
            return;
        }
        break;
    }
    assignName(at->name, std::move(v), env);
}

void Interp::assignTarget(Node* t, const Value& v, const EnvRef& env, bool defineLocal) {
    switch (t->k) {
        case NK::Name:
            if (defineLocal) env->define(t->name, v);
            else assignNameAt(t, v, env);
            return;
        case NK::Attr: {
            Value obj = eval(t->a, env);
            if (isKind(obj, Kind::Instance)) { Value c = v; if (setFieldFast(*this, as<InstanceObj>(obj), t->name, c)) return; }
            setAttr(obj, t->name, v);
            return;
        }
        case NK::Index: {
            Value obj = eval(t->a, env);
            if (t->list.size() == 1 && t->list[0]->k != NK::Slice) {
                Value key = eval(t->list[0], env);
                if (key.isInt() && isKind(obj, Kind::List) && !as<ListObj>(obj)->elem) {
                    auto& items = as<ListObj>(obj)->items;
                    if (key.i >= 0 && key.i < (int64_t)items.size()) { items[(size_t)key.i] = v; return; }
                }
                setItem(obj, key, v);
            } else if (t->list.size() == 1 && (isKind(obj, Kind::Matrix) || isTensor(obj))) {
                Node* sn = t->list[0];
                auto sl = makeObj<SliceObj>();
                if (sn->a) sl->lo = eval(sn->a, env);
                if (sn->b) sl->hi = eval(sn->b, env);
                if (sn->c) sl->step = eval(sn->c, env);
                setItem(obj, Value::obj(sl), v);
            } else if (t->list.size() == 1) {
                Node* sl = t->list[0];
                if (!isKind(obj, Kind::List)) raise("TypeError", "przypisanie do wycinka wymaga listy");
                auto& items = as<ListObj>(obj)->items;
                int64_t n = (int64_t)items.size();
                int64_t lo = sl->a ? eval(sl->a, env).i : 0, hi = sl->b ? eval(sl->b, env).i : n;
                if (lo < 0) lo += n;
                if (hi < 0) hi += n;
                lo = std::clamp<int64_t>(lo, 0, n); hi = std::clamp<int64_t>(hi, lo, n);
                std::vector<Value> repl = toVector(v);
                for (auto& z : repl) z = checkElem(as<ListObj>(obj)->elem, z, "element List");
                items.erase(items.begin() + lo, items.begin() + hi);
                items.insert(items.begin() + lo, repl.begin(), repl.end());
            } else {
                std::vector<Value> keys;
                for (Node* k : t->list) {
                    if (k->k == NK::Slice) {
                        auto sl = makeObj<SliceObj>();
                        if (k->a) sl->lo = eval(k->a, env);
                        if (k->b) sl->hi = eval(k->b, env);
                        if (k->c) sl->step = eval(k->c, env);
                        keys.push_back(Value::obj(sl));
                    } else keys.push_back(eval(k, env));
                }
                setItem(obj, mkTuple(keys), v);
            }
            return;
        }
        case NK::Tuple: case NK::List:
            unpack(t, v, env, defineLocal);
            return;
        default:
            curLine = t->line;
            raise("SyntaxError", "niepoprawny cel przypisania");
    }
}

void Interp::unpack(Node* t, const Value& v, const EnvRef& env, bool defineLocal) {
    std::vector<Value> items = toVector(v);
    size_t n = t->list.size();
    int star = -1;
    for (size_t i = 0; i < n; i++) if (t->list[i]->k == NK::Starred) star = (int)i;
    if (star < 0) {
        if (items.size() != n)
            raise("ValueError", "rozpakowanie: oczekiwano " + std::to_string(n) + " wartości, otrzymano " + std::to_string(items.size()));
        for (size_t i = 0; i < n; i++) assignTarget(t->list[i], items[i], env, defineLocal);
        return;
    }
    if (items.size() < n - 1) raise("ValueError", "za mało wartości do rozpakowania");
    size_t after = n - star - 1;
    for (int i = 0; i < star; i++) assignTarget(t->list[i], items[i], env, defineLocal);
    std::vector<Value> mid(items.begin() + star, items.end() - after);
    assignTarget(t->list[star]->a, mkList(mid), env, defineLocal);
    for (size_t i = 0; i < after; i++) assignTarget(t->list[star + 1 + i], items[items.size() - after + i], env, defineLocal);
}

// ======================================================================= bloki
Sig Interp::execStatements(Node* blk, const EnvRef& env) {
    try {
        for (Node* s : blk->list) {
            Sig r = execRaw(s, env);
            if (r != Sig::None) return r;
        }
        return Sig::None;
    } catch (ControlSignal& c) {      // return / break / continue wewnątrz wyrażenia blokowego
        return c.sig;
    }
}

Sig Interp::execBlock(Node* blk, const EnvRef& env, bool newScope) {
    if (!hasDefer(blk)) return newScope && (g_debugHook || needsScope(blk, env.get())) ? execStatements(blk, newEnv(env)) : execStatements(blk, env);
    EnvRef e = newScope ? newEnv(env) : env;
    std::vector<std::pair<Node*, EnvRef>> defers;
    deferStack.push_back(&defers);
    Sig r;
    try {
        r = execStatements(blk, e);
    } catch (AxThrow& ex) {
        pending = ex.exc;
        r = Sig::Raise;
    } catch (...) {
        deferStack.pop_back();
        runDefers(defers);
        throw;
    }
    deferStack.pop_back();
    runDefers(defers);
    return r;
}

// Wyrażenia defer, od ostatniego; wynik funkcji i zgłoszony wyjątek przetrwają ich wykonanie.
void Interp::runDefers(const std::vector<std::pair<Node*, EnvRef>>& defers) {
    if (defers.empty()) return;
    Value savedRet = retVal, savedExc = std::move(pending);
    for (auto it = defers.rbegin(); it != defers.rend(); ++it) eval(it->first, it->second);
    retVal = savedRet;
    pending = std::move(savedExc);
}

Value Interp::blockValueE(Node* blk, const EnvRef& env) {
    EnvRef e = newEnv(env);
    std::vector<std::pair<Node*, EnvRef>> defers;
    deferStack.push_back(&defers);
    auto run = [&]() -> Value {
        for (size_t i = 0, n = blk->list.size(); i < n; i++) {
            Node* s = blk->list[i];
            if (i + 1 == n && s->k == NK::ExprStmt) {
                curLine = s->line;
                return evalE(s->a, e);
            }
            if (i + 1 == n && s->k == NK::Match) {      // ostatnia instrukcja if / match także zwraca wartość
                Sig sg = Sig::None;
                Value v = execMatchE(s, e, true, &sg);
                if (!v.isErr() && sg != Sig::None) throw ControlSignal{sg};
                return v;
            }
            if (i + 1 == n && s->k == NK::If) {
                for (size_t k = 0; k < s->list.size(); k++) {
                    Value c = evalE(s->list[k], e);
                    if (c.isErr()) return c;
                    if (truthy(c)) return blockValueE(s->list2[k], e);
                }
                return s->c ? blockValueE(s->c, e) : Value();
            }
            Sig r = exec(s, e);
            if (r == Sig::Raise) return Value::err();
            if (r != Sig::None) throw ControlSignal{r};
        }
        return Value();
    };
    Value result;
    try {
        result = run();
    } catch (AxThrow& ex) {
        result = failWith(ex.exc);
    } catch (...) {
        deferStack.pop_back();
        runDefers(defers);
        throw;
    }
    deferStack.pop_back();
    runDefers(defers);
    return result;
}

// ======================================================================= instrukcje
Sig Interp::exec(Node* s, const EnvRef& env) {
    try {
        return execRaw(s, env);
    } catch (ControlSignal& c) {
        return c.sig;
    }
}

AX_NOINLINE Sig Interp::execAssign(Node* s, const EnvRef& env) {
    if (s->list.size() != 1) return execInner(s, env);
    Node* t = s->list[0];
    if (t->k == NK::Name) {
        Value v = evalE(s->a, env);
        if (v.isErr()) return Sig::Raise;
        assignNameAt(t, std::move(v), env);
        return Sig::None;
    }
    if (t->k != NK::Index || t->list.size() != 1 || t->list[0]->k == NK::Slice) return execInner(s, env);
    Value v = evalE(s->a, env); if (v.isErr()) return Sig::Raise;
    if (const Value* o = peek(*this, t->a, env)) {
        const Value* k = peek(*this, t->list[0], env);
        if (k && k->isInt() && isKind(*o, Kind::List) && !as<ListObj>(*o)->elem) {
            auto& items = as<ListObj>(*o)->items;
            if (k->i >= 0 && k->i < (int64_t)items.size()) { items[(size_t)k->i] = std::move(v); return Sig::None; }
        }
    }
    Value obj = evalE(t->a, env); if (obj.isErr()) return Sig::Raise;
    Value key = evalE(t->list[0], env); if (key.isErr()) return Sig::Raise;
    if (key.isInt() && isKind(obj, Kind::List) && !as<ListObj>(obj)->elem) {
        auto& items = as<ListObj>(obj)->items;
        if (key.i >= 0 && key.i < (int64_t)items.size()) { items[(size_t)key.i] = std::move(v); return Sig::None; }
    }
    setItem(obj, key, v);
    return Sig::None;
}

AX_NOINLINE Sig Interp::execAugAssign(Node* s, const EnvRef& env) {
    Node* t = s->a;
    if (t->k != NK::Name) return execInner(s, env);
    const Value* r = peek(*this, s->b, env);
    Value rhs;
    if (!r) {
        // lewa strona jest odczytywana przed obliczeniem prawej
        Value cur = evalE(t, env), nv;
        if (cur.isErr()) return Sig::Raise;
        rhs = evalE(s->b, env); if (rhs.isErr()) return Sig::Raise;
        curLine = s->line;
        if (!arithFast(s->op, cur, rhs, nv)) { nv = binopE(s->op, cur, rhs, true); if (nv.isErr()) return Sig::Raise; }
        if (!(nv.isObj() && cur.isObj() && nv.o == cur.o)) assignNameAt(t, std::move(nv), env);
        return Sig::None;
    }
    if (Var* v = env->classBody ? nullptr : findLocal(t, env.get())) {
        Value nv;
        // tekst, do którego nie ma innych odwołań: dopisanie w miejscu zamiast kopii całości
        if (s->op == OP_ADD && !v->isConst && isKind(v->v, Kind::Str) && v->v.o->rc == 1 && isKind(*r, Kind::Str)) {
            as<StrObj>(v->v)->s += as<StrObj>(*r)->s;
            as<StrObj>(v->v)->hash = 0;
            return Sig::None;
        }
        if (!v->isConst && arithFast(s->op, v->v, *r, nv) && (!v->type || coerceFast(nv, v->type))) { v->v = std::move(nv); return Sig::None; }
    }
    rhs = *r;
    Value cur = evalE(t, env), nv;
    if (cur.isErr()) return Sig::Raise;
    nv = binopE(s->op, cur, rhs, true);
    if (nv.isErr()) return Sig::Raise;
    if (!(nv.isObj() && cur.isObj() && nv.o == cur.o)) assignNameAt(t, std::move(nv), env);
    return Sig::None;
}

// Najczęstsze instrukcje; pozostałe wykonuje execInner.
Sig Interp::execRaw(Node* s, const EnvRef& env) {
    if (g_debugHook) g_debugHook(s, env);
    if (coverage) coverageHit(*this, env->file, s->line);
    curLine = s->line;
    switch (s->k) {
        case NK::ExprStmt: {
            Value v = evalE(s->a, env); if (v.isErr()) return Sig::Raise;
            if (replMode && frames.empty() && !v.isNone()) replEcho(v);
            return Sig::None;
        }
        case NK::Assign: return execAssign(s, env);
        case NK::AugAssign: return execAugAssign(s, env);
        case NK::Return:
            retVal = s->a ? evalE(s->a, env) : Value();
            if (retVal.isErr()) { retVal = Value(); return Sig::Raise; }
            return Sig::Return;
        case NK::If: {
            for (size_t i = 0, n = s->list.size(); i < n; i++) {
                Value c = evalE(s->list[i], env); if (c.isErr()) return Sig::Raise;
                if (c.isBool() ? c.b : truthy(c)) return execBlock(s->list2[i], env, true);
            }
            if (s->c) return execBlock(s->c, env, true);
            return Sig::None;
        }
        case NK::While: return execWhile(s, env);
        case NK::For: return execFor(s, env);
        default: break;
    }
    return execInner(s, env);
}

AX_NOINLINE void Interp::replEcho(const Value& v) {
    std::string r = repr(v);
    std::fwrite(r.data(), 1, r.size(), stdout);
    std::fputc('\n', stdout);
}

AX_NOINLINE Sig Interp::execInner(Node* s, const EnvRef& env) {
    switch (s->k) {
        case NK::Assign: {
            Value v = evalE(s->a, env); if (v.isErr()) return Sig::Raise;
            for (Node* t : s->list) assignTarget(t, v, env);
            return Sig::None;
        }
        case NK::AugAssign: {
            Node* t = s->a;
            if (t->k == NK::Attr) {
                Value obj = evalE(t->a, env); if (obj.isErr()) return Sig::Raise;
                Value cur = getAttrE(obj, t->name), nv;
                if (cur.isErr()) return Sig::Raise;
                Value rhs = evalE(s->b, env); if (rhs.isErr()) return Sig::Raise;
                if (!arithFast(s->op, cur, rhs, nv)) { nv = binopE(s->op, cur, rhs, true); if (nv.isErr()) return Sig::Raise; }
                if (!isKind(obj, Kind::Instance) || !setFieldFast(*this, as<InstanceObj>(obj), t->name, nv)) setAttr(obj, t->name, nv);
            } else if (t->k == NK::Index && t->list.size() == 1 && t->list[0]->k != NK::Slice) {
                Value obj = evalE(t->a, env); if (obj.isErr()) return Sig::Raise;
                Value key = evalE(t->list[0], env); if (key.isErr()) return Sig::Raise;
                Value cur = getItemE(obj, key), nv;
                if (cur.isErr()) return Sig::Raise;
                Value rhs = evalE(s->b, env); if (rhs.isErr()) return Sig::Raise;
                if (!arithFast(s->op, cur, rhs, nv)) { nv = binopE(s->op, cur, rhs, true); if (nv.isErr()) return Sig::Raise; }
                setItem(obj, key, nv);
            } else if (t->k == NK::Index) {        // A[i, j] += x, A[1:3, :] *= 2 (macierze i tensory)
                Value obj = evalE(t->a, env); if (obj.isErr()) return Sig::Raise;
                if (t->list.size() == 1 && !isKind(obj, Kind::Matrix) && !isTensor(obj)) raise("SyntaxError", "niepoprawny cel przypisania złożonego");
                std::vector<Value> keys;
                for (Node* k : t->list) {
                    if (k->k != NK::Slice) { keys.push_back(eval(k, env)); continue; }
                    auto sl = makeObj<SliceObj>();
                    if (k->a) sl->lo = eval(k->a, env);
                    if (k->b) sl->hi = eval(k->b, env);
                    if (k->c) sl->step = eval(k->c, env);
                    keys.push_back(Value::obj(sl));
                }
                const Value key = keys.size() == 1 ? keys[0] : mkTuple(keys);
                Value cur = getItemE(obj, key);
                if (cur.isErr()) return Sig::Raise;
                Value rhs = evalE(s->b, env); if (rhs.isErr()) return Sig::Raise;
                Value nv = binopE(s->op, cur, rhs, true);
                if (nv.isErr()) return Sig::Raise;
                setItem(obj, key, nv);
            } else {
                raise("SyntaxError", "niepoprawny cel przypisania złożonego");
            }
            return Sig::None;
        }
        case NK::Decl: {
            if (env->classBody) {
                ClassObj* c = env->classBody;
                FieldInfo fi;
                fi.name = s->name;
                fi.type = s->type;
                fi.deflt = s->a;
                fi.readonly = s->ival != 0;
                for (Node* dn : s->list2) {
                    Value at;
                    if (!asAttribute(eval(dn, env), at)) raise("TypeError", "przed polem '" + nameOf(s->name) + "' może stać tylko atrybut (klasa pochodna Attribute)");
                    fi.attributes.push_back(at);
                }
                if (s->op) c->memberAccess[s->name] = (uint8_t)s->op;
                if (s->flag) {  // const w klasie = atrybut klasy
                    env->define(s->name, eval(s->a, env), s->type, true);
                    return Sig::None;
                }
                if (s->flag2) {  // static: atrybut klasy, wspólny dla wszystkich obiektów
                    Value v = s->a ? eval(s->a, env) : zeroValue(s->type);
                    if (s->type) v = coerce(v, s->type, env, nameOf(s->name).c_str());
                    env->define(s->name, v);
                    c->staticNames.insert(s->name);
                    return Sig::None;
                }
                c->fields.push_back(fi);
                return Sig::None;
            }
            Value v = s->a ? eval(s->a, env) : zeroValue(s->type);
            if (s->type) v = coerce(v, s->type, env, nameOf(s->name).c_str());
            env->define(s->name, v, s->flag ? nullptr : s->type, s->flag);
            return Sig::None;
        }
        case NK::Break: sigLabel = s->name; return Sig::Break;
        case NK::Continue: sigLabel = s->name; return Sig::Continue;
        case NK::Pass: case NK::Global: case NK::Nonlocal: return Sig::None;
        case NK::Raise: {
            static const int causeId = N("__cause__"), contextId = N("__context__");
            if (!s->a) {
                if (handling.empty()) raise("RuntimeError", "brak aktywnego wyjątku do ponownego zgłoszenia");
                pending = handling.back();
                return Sig::Raise;
            }
            Value e = evalE(s->a, env); if (e.isErr()) return Sig::Raise;
            if (isKind(e, Kind::Class)) { Args a; e = callE(e, a); if (e.isErr()) return Sig::Raise; }
            if (s->b && isKind(e, Kind::Instance)) {
                Value cause = evalE(s->b, env); if (cause.isErr()) return Sig::Raise;
                if (isKind(cause, Kind::Class)) { Args a; cause = call(cause, a); }
                as<InstanceObj>(e)->setField(causeId, cause);
            } else if (!handling.empty() && isKind(e, Kind::Instance)) {
                as<InstanceObj>(e)->setField(contextId, handling.back());
            }
            (void)failValue(std::move(e));
            return Sig::Raise;
        }
        case NK::Defer:
            if (deferStack.empty()) raise("SyntaxError", "'defer' poza blokiem");
            deferStack.back()->emplace_back(s->a, env);
            return Sig::None;
        case NK::Import: execImport(s, env); return Sig::None;
        case NK::ImportFrom: execImportFrom(s, env); return Sig::None;
        case NK::Try: return execTry(s, env);
        case NK::With: return execWith(s, 0, env);
        case NK::Match: {
            Sig sg = Sig::None;
            if (execMatchE(s, env, false, &sg).isErr()) return Sig::Raise;
            return sg;
        }
        case NK::FuncDef: {
            FuncDecl* fd = s->fn;
            Value f = Value::obj(makeObj<FunctionObj>(fd, env));
            std::vector<Value> attrs;
            size_t realDecorators = 0;
            for (auto it = fd->decorators.rbegin(); it != fd->decorators.rend(); ++it) {
                Value dec = eval(*it, env), at;
                if (asAttribute(dec, at)) { attrs.insert(attrs.begin(), at); continue; }
                realDecorators++;
                f = call1(dec, f);
            }
            if (!attrs.empty() && isKind(f, Kind::Function)) {
                auto* fo = as<FunctionObj>(f);
                fo->attributes.insert(fo->attributes.end(), attrs.begin(), attrs.end());
            }
            if (!fd->extendType.empty()) {   // metoda rozszerzająca: fun str.krzycz() { ... this ... }
                int tid = intern(fd->extendType);
                Var* tv = env->find(tid);
                if (!tv) tv = builtins->find(tid);
                std::string key = fd->extendType;
                if (tv && isKind(tv->v, Kind::Class)) {
                    auto* c = as<ClassObj>(tv->v);
                    key = c->name;
                    if (!c->lookup(fd->nameId)) c->attrs[fd->nameId] = f;   // klasy użytkownika: zwykła metoda
                } else if (!tv) raise("NameError", "metoda rozszerzająca: nieznany typ '" + fd->extendType + "'");
                else raise("TypeError", "metoda rozszerzająca: '" + fd->extendType + "' nie jest typem");
                extensions[key][fd->nameId] = f;
                return Sig::None;
            }
            if (realDecorators == 0) f = defineFunction(fd, env, f);
            if (fd->access && env->classBody) env->classBody->memberAccess[fd->nameId] = (uint8_t)fd->access;
            env->define(fd->nameId, f);
            return Sig::None;
        }
        case NK::ClassDef: execClassDef(s, env); return Sig::None;
        case NK::Block:
            if (s->flag2 || !s->flag) return execStatements(s, env);   // extern / grupa importów
            return execBlock(s, env, true);
        case NK::TypeAliasDef:
            env->define(s->name, Value::obj(makeObj<TypeAliasObj>(nameOf(s->name), s->type, env)));
            return Sig::None;
        case NK::Test:
            if (testMode) pendingTests.push_back(PendingTest{s, env, curFile});
            return Sig::None;
        case NK::PropDef: {
            ClassObj* c = env->classBody;
            if (!c) raise("SyntaxError", "'prop' może wystąpić tylko w ciele klasy");
            if (s->op) c->memberAccess[s->name] = (uint8_t)s->op;
            if (s->flag) {   // automatyczna: { get; set; } = pole (bez set: tylko do odczytu poza konstruktorem)
                FieldInfo fi;
                fi.name = s->name;
                fi.type = s->type;
                fi.deflt = s->c;
                fi.readonly = s->flag2;
                for (Node* dn : s->list2) {
                    Value at;
                    if (!asAttribute(eval(dn, env), at)) raise("TypeError", "przed właściwością '" + nameOf(s->name) + "' może stać tylko atrybut (klasa pochodna Attribute)");
                    fi.attributes.push_back(at);
                }
                if (s->ival) c->setAccess[s->name] = (uint8_t)s->ival;
                c->fields.push_back(fi);
                return Sig::None;
            }
            auto p = makeObj<PropertyObj>();
            p->getter = Value::obj(makeObj<FunctionObj>(s->a->fn, env));
            if (s->b) p->setter = Value::obj(makeObj<FunctionObj>(s->b->fn, env));
            p->setAccess = (uint8_t)s->ival;
            env->define(s->name, Value::obj(p));
            return Sig::None;
        }
        default:
            raise("SyntaxError", "nieobsługiwana instrukcja");
    }
}

Sig Interp::execWhile(Node* s, const EnvRef& env) {
    int label = s->name;
    EnvRef be;
    for (;;) {
        Value c = evalE(s->a, env);
        if (c.isErr()) return Sig::Raise;
        if (!(c.isBool() ? c.b : truthy(c))) break;
        Sig r;
        if (!g_debugHook && !hasDefer(s->b) && !needsScope(s->b, env.get())) r = execStatements(s->b, env);
        else {
            if (!be || be->rc != 1) be = newEnv(env);      // zasięg przechwycony (lambda, zadanie): nowy na każdy obieg
            r = execBlock(s->b, be, false);
            if (be->rc == 1) be->clearVars();
        }
        if (r == Sig::Break) {
            if (sigLabel < 0 || sigLabel == label) { sigLabel = -1; return Sig::None; }
            return r;
        }
        if (r == Sig::Continue) {
            if (sigLabel < 0 || sigLabel == label) { sigLabel = -1; continue; }
            return r;
        }
        if (r == Sig::Return || r == Sig::Raise) return r;
    }
    if (s->c) return execBlock(s->c, env, true);
    return Sig::None;
}

Sig Interp::execFor(Node* s, const EnvRef& env) {
    int label = s->name;
    Value it = evalE(s->b, env); if (it.isErr()) return Sig::Raise;
    Sig out = Sig::None;
    bool broke = false;
    EnvRef ie;
    const bool plain = !hasDefer(s->c);
    auto body = [&](const Value& item) -> bool {
        if (!ie || ie->rc != 1) ie = newEnv(env);
        if (s->a->k == NK::Name) {
            if (ie->vars.size() == 1) {      // zasięg z poprzedniego obiegu
                Var& lv = ie->vars[0];
                lv.v = item; lv.type = nullptr; lv.isConst = false;
            }
            else ie->add(s->a->name, item);
        } else assignTarget(s->a, item, ie, true);
        Sig r = plain ? execStatements(s->c, ie) : execBlock(s->c, ie, false);
        if (ie->rc == 1 && (ie->vars.size() != 1 || s->a->k != NK::Name)) ie->clearVars();
        if (r == Sig::Break) {
            if (sigLabel < 0 || sigLabel == label) { sigLabel = -1; broke = true; return false; }
            out = r; broke = true; return false;
        }
        if (r == Sig::Continue) {
            if (sigLabel < 0 || sigLabel == label) { sigLabel = -1; return true; }
            out = r; broke = true; return false;
        }
        if (r == Sig::Return || r == Sig::Raise) { out = r; broke = true; return false; }
        return true;
    };
    if (isKind(it, Kind::Range)) {
        auto* r = as<RangeObj>(it);
        for (int64_t i = 0, n = r->length(); i < n; i++) if (!body(Value::integer(r->start + i * r->step))) break;
    } else if (isKind(it, Kind::List)) {
        auto* l = as<ListObj>(it);
        for (size_t i = 0; i < l->items.size(); i++) { Value x = l->items[i]; if (!body(x)) break; }
    } else if (isKind(it, Kind::Generator)) {
        auto* g = as<GeneratorObj>(it);
        Value x;
        for (int r; (r = genNextE(g, Value(), x)) != 0;) {
            if (r < 0) return Sig::Raise;
            if (!body(x)) break;
        }
    } else iterate(it, body);
    if (!broke && s->d) return execBlock(s->d, env, true);
    return out;
}

Sig Interp::execTry(Node* s, const EnvRef& env) {
    auto runBody = [&]() -> Sig {
        Sig r = Sig::None;
        bool handles = !s->list.empty();
        struct DepthGuard { int& d; bool on; DepthGuard(int& x, bool o) : d(x), on(o) { if (on) d++; } ~DepthGuard() { if (on) d--; } };
        try {
            DepthGuard g(tryDepth, handles);
            r = execBlock(s->a, env, true);
        } catch (AxThrow& ex) {
            pending = ex.exc;
            r = Sig::Raise;
        }
        if (r == Sig::Raise) {
            if (!handles) return r;
            Value exc = std::move(pending);
            if (s->list[0]->flag) {   // except* — grupy wyjątków (jak w Pythonie 3.11)
                static int excsId = N("exceptions"), msgId = N("message");
                ClassObj* groupCls = cls("ExceptionGroup");
                std::vector<Value> rest;
                std::string gmsg = "";
                bool wasGroup = isKind(exc, Kind::Instance) && as<InstanceObj>(exc)->cls->isSubclassOf(groupCls);
                if (wasGroup) {
                    auto* gi = as<InstanceObj>(exc);
                    if (Value* l = gi->field(excsId)) rest = toVector(*l);
                    if (Value* m = gi->field(msgId)) gmsg = str(*m);
                } else rest.push_back(exc);
                Ref groupRef(groupCls);
                for (Node* h : s->list) {
                    if (rest.empty()) break;
                    std::vector<Value> matched, unmatched;
                    Value t = h->a ? eval(h->a, env) : Value();
                    for (auto& e : rest) {
                        bool m = !h->a;
                        if (isKind(t, Kind::Class)) m = isInstance(e, as<ClassObj>(t));
                        else if (isKind(t, Kind::Tuple))
                            for (auto& c : as<TupleObj>(t)->items) if (isKind(c, Kind::Class) && isInstance(e, as<ClassObj>(c))) m = true;
                        (m ? matched : unmatched).push_back(e);
                    }
                    rest = unmatched;
                    if (matched.empty()) continue;
                    Args ga;
                    ga.pos.push_back(mkStr(gmsg));
                    ga.pos.push_back(mkList(matched));
                    Value grp = call(Value::obj(groupRef), ga);
                    handling.push_back(grp);
                    struct Pop { std::vector<Value>& h; ~Pop() { h.pop_back(); } } pop{handling};
                    EnvRef he = newEnv(env);
                    if (h->name >= 0) he->define(h->name, grp);
                    Sig hr = execBlock(h->b, he, false);
                    if (hr != Sig::None) return hr;
                }
                if (!rest.empty()) {
                    if (!wasGroup && rest.size() == 1) { pending = exc; return Sig::Raise; }
                    Args ga;
                    ga.pos.push_back(mkStr(gmsg));
                    ga.pos.push_back(mkList(rest));
                    raiseValue(call(Value::obj(groupRef), ga));
                }
                return Sig::None;
            }
            Node* handler = nullptr;
            for (Node* h : s->list) {
                if (!h->a) { handler = h; break; }
                Value t = evalE(h->a, env);
                if (t.isErr()) return Sig::Raise;
                bool m = false;
                if (isKind(t, Kind::Class)) m = isInstance(exc, as<ClassObj>(t));
                else if (isKind(t, Kind::Tuple)) {
                    for (auto& c : as<TupleObj>(t)->items) if (isKind(c, Kind::Class) && isInstance(exc, as<ClassObj>(c))) { m = true; break; }
                } else raise("TypeError", "except wymaga klasy wyjątku lub krotki klas");
                if (m) { handler = h; break; }
            }
            if (!handler) { pending = std::move(exc); return Sig::Raise; }
            handling.push_back(exc);
            struct Pop { std::vector<Value>& h; ~Pop() { h.pop_back(); } } pop{handling};
            EnvRef he = newEnv(env);
            if (handler->name >= 0) he->define(handler->name, exc);
            return execBlock(handler->b, he, false);
        }
        if (s->b && r == Sig::None) r = execBlock(s->b, env, true);
        return r;
    };
    if (!s->c) return runBody();
    Sig r;
    try {
        r = runBody();
    } catch (AxThrow& ex) {
        pending = ex.exc;
        r = Sig::Raise;
    }
    Value savedRet = std::move(retVal), savedExc = std::move(pending);
    int savedLabel = sigLabel;
    Sig f = execBlock(s->c, env, true);
    if (f != Sig::None) return f;
    retVal = std::move(savedRet);
    pending = std::move(savedExc);
    sigLabel = savedLabel;
    return r;
}

Sig Interp::execWith(Node* s, size_t idx, const EnvRef& env) {
    if (idx >= s->list.size()) return execBlock(s->c, env, true);
    Node* item = s->list[idx];
    Value cm = evalE(item->a, env);
    if (cm.isErr()) return Sig::Raise;
    static int enter = N("__enter__"), exit_ = N("__exit__");
    Value bound = cm;
    bool isInst = isKind(cm, Kind::Instance);
    if (isInst) {
        if (!findInstanceMethod(as<InstanceObj>(cm), enter)) raise("TypeError", "obiekt '" + typeName(cm) + "' nie jest menedżerem kontekstu (__enter__)");
        Args a;
        bound = callMethod(cm, enter, a);
    } else if (!isKind(cm, Kind::File)) {
        raise("TypeError", "obiekt '" + typeName(cm) + "' nie obsługuje 'with'");
    }
    EnvRef we = newEnv(env);
    if (item->b) assignTarget(item->b, bound, we, true);
    auto doExit = [&](const Value* exc) -> bool {
        if (isInst) {
            Args a;
            if (exc) { a.pos.push_back(Value::obj(as<InstanceObj>(*exc)->clsRef)); a.pos.push_back(*exc); a.pos.push_back(Value()); }
            else { a.pos.resize(3); }
            return truthy(callMethod(cm, exit_, a));
        }
        auto* f = as<FileObj>(cm);
        if (f->fp) { std::fclose(f->fp); f->fp = nullptr; }
        return false;
    };
    Sig r;
    try {
        r = execWith(s, idx + 1, we);
    } catch (AxThrow& ex) {
        pending = ex.exc;
        r = Sig::Raise;
    }
    if (r == Sig::Raise) {
        Value exc = std::move(pending);
        if (doExit(&exc)) return Sig::None;
        pending = std::move(exc);
        return r;
    }
    doExit(nullptr);
    return r;
}

Value Interp::execMatchE(Node* s, const EnvRef& env, bool asExpr, Sig* sigOut) {
    Value subj = evalE(s->a, env);
    if (subj.isErr()) return subj;
    for (Node* c : s->list) {
        EnvRef ce = newEnv(env);
        if (!matchPattern(c->a, subj, ce)) continue;
        if (c->b && !truthy(eval(c->b, ce))) continue;
        if (c->flag) {
            if (asExpr) return blockValueE(c->c, ce);
            Sig r = execBlock(c->c, ce, false);
            if (r == Sig::Raise) return Value::err();
            if (sigOut) *sigOut = r;
            return Value();
        }
        curLine = c->c->line;
        return evalE(c->c, ce);
    }
    if (asExpr) return fail("ValueError", "żaden 'case' nie pasuje do wartości " + repr(subj));
    return Value();
}

bool Interp::matchPattern(Node* p, const Value& v, const EnvRef& env) {
    switch (p->k) {
        case NK::PWild: return true;
        case NK::PCapture: env->define(p->name, v); return true;
        case NK::PValue: {
            Value x = eval(p->a, env);
            if (p->flag) return v.isNum() && contains(x, v);
            return equals(v, x);
        }
        case NK::PAs:
            if (!matchPattern(p->a, v, env)) return false;
            env->define(p->name, v);
            return true;
        case NK::POr:
            for (Node* q : p->list) if (matchPattern(q, v, env)) return true;
            return false;
        case NK::PSeq: {
            if (!isKind(v, Kind::List) && !isKind(v, Kind::Tuple)) return false;
            auto& items = isKind(v, Kind::List) ? as<ListObj>(v)->items : as<TupleObj>(v)->items;
            int star = -1;
            for (size_t i = 0; i < p->list.size(); i++) if (p->list[i]->k == NK::PStar) star = (int)i;
            size_t n = p->list.size();
            if (star < 0) {
                if (items.size() != n) return false;
                for (size_t i = 0; i < n; i++) if (!matchPattern(p->list[i], items[i], env)) return false;
                return true;
            }
            if (items.size() < n - 1) return false;
            size_t after = n - star - 1;
            for (int i = 0; i < star; i++) if (!matchPattern(p->list[i], items[i], env)) return false;
            for (size_t i = 0; i < after; i++)
                if (!matchPattern(p->list[star + 1 + i], items[items.size() - after + i], env)) return false;
            std::vector<Value> mid(items.begin() + star, items.end() - after);
            if (nameOf(p->list[star]->name) != "_") env->define(p->list[star]->name, mkList(mid));
            return true;
        }
        case NK::PMap: {
            if (!isKind(v, Kind::Dict)) return false;
            auto* d = as<DictObj>(v);
            for (size_t i = 0; i < p->list.size(); i++) {
                Value* x = d->find(eval(p->list[i], env));
                if (!x || !matchPattern(p->list2[i], *x, env)) return false;
            }
            return true;
        }
        case NK::PClass: {
            Value c = eval(p->a, env);
            if (!isKind(c, Kind::Class)) raise("TypeError", "wzorzec klasy wymaga typu");
            ClassObj* co = as<ClassObj>(c);
            if (!isInstance(v, co)) return false;
            if (!p->list.empty()) {
                if (co->flavor == ClassFlavor::Builtin) {
                    if (p->list.size() != 1) raise("TypeError", "wzorzec typu wbudowanego przyjmuje jeden argument");
                    if (!matchPattern(p->list[0], v, env)) return false;
                } else {
                    std::vector<int> order;
                    static int ma = N("__match_args__");
                    if (const Value* m = co->lookup(ma)) {
                        for (auto& x : toVector(*m)) order.push_back(intern(str(x)));
                    } else if (isKind(v, Kind::Instance)) {
                        auto* inst = as<InstanceObj>(v);
                        if (co->flavor == ClassFlavor::Variant || !co->fields.empty() || inst->cls->flavor == ClassFlavor::Struct) {
                            if (!inst->cls->fields.empty()) for (auto& f : inst->cls->fields) order.push_back(f.name);
                            else for (auto& f : inst->fields) order.push_back(f.first);
                        } else for (auto& f : inst->fields) order.push_back(f.first);
                    }
                    if (p->list.size() > order.size()) raise("TypeError", "za dużo argumentów pozycyjnych we wzorcu " + co->name);
                    for (size_t i = 0; i < p->list.size(); i++) {
                        Value x;
                        if (!tryGetAttr(v, order[i], x)) return false;
                        if (!matchPattern(p->list[i], x, env)) return false;
                    }
                }
            }
            for (size_t i = 0; i < p->names.size(); i++) {
                Value x;
                if (!tryGetAttr(v, p->names[i], x)) return false;
                if (!matchPattern(p->list2[i], x, env)) return false;
            }
            return true;
        }
        default:
            raise("SyntaxError", "niepoprawny wzorzec");
    }
}

// ======================================================================= klasy
static void computeMro(Interp& I, ClassObj* c) {
    // linearyzacja C3
    std::vector<std::vector<ClassObj*>> seqs;
    for (ClassObj* b : c->bases) seqs.push_back(b->mro);
    seqs.push_back(c->bases);
    c->mro.clear();
    c->mro.push_back(c);
    for (;;) {
        seqs.erase(std::remove_if(seqs.begin(), seqs.end(), [](auto& s) { return s.empty(); }), seqs.end());
        if (seqs.empty()) break;
        ClassObj* cand = nullptr;
        for (auto& s : seqs) {
            ClassObj* h = s[0];
            bool inTail = false;
            for (auto& s2 : seqs) if (std::find(s2.begin() + 1, s2.end(), h) != s2.end()) { inTail = true; break; }
            if (!inTail) { cand = h; break; }
        }
        if (!cand) I.raise("TypeError", "nie można ustalić spójnej kolejności MRO dla klasy " + c->name);
        c->mro.push_back(cand);
        for (auto& s : seqs) if (!s.empty() && s[0] == cand) s.erase(s.begin());
    }
}

void Interp::execClassDef(Node* s, const EnvRef& env) {
    ClassDecl* cd = s->cls;
    auto co = makeObj<ClassObj>(cd->name);
    ClassObj* c = co.get();
    c->flavor = cd->kind == ClassKind::Struct ? ClassFlavor::Struct
              : cd->kind == ClassKind::Interface ? ClassFlavor::Interface
              : cd->kind == ClassKind::Enum ? ClassFlavor::Enum : ClassFlavor::Class;
    for (Node* b : cd->bases) {
        Value bv = eval(b, env);
        if (!isKind(bv, Kind::Class)) raise("TypeError", "klasa bazowa musi być typem, otrzymano " + typeName(bv));
        ClassObj* bc = as<ClassObj>(bv);
        if (bc->flavor == ClassFlavor::Builtin && bc->name != "object") {
            if (!bc->ctor || bc->genericBase || bc->name == "type" || bc->name == "function" || bc->name == "module")
                raise("TypeError", "dziedziczenie po typie wbudowanym '" + bc->name + "' nie jest obsługiwane");
            if (c->builtinBase && c->builtinBase != bc) raise("TypeError", "klasa może dziedziczyć tylko po jednym typie wbudowanym");
            c->builtinBase = bc;
        }
        if (bc->builtinBase) {
            if (c->builtinBase && c->builtinBase != bc->builtinBase) raise("TypeError", "klasa może dziedziczyć tylko po jednym typie wbudowanym");
            c->builtinBase = bc->builtinBase;
        }
        if (bc->flavor == ClassFlavor::Struct) raise("TypeError", "struct nie może być klasą bazową");
        c->bases.push_back(bc);
        c->baseRefs.push_back(bv.o);
    }
    computeMro(*this, c);
    c->defEnv = env;
    c->typeParams = cd->typeParams;
    c->typeConstraints = cd->typeConstraints;
    // ciało klasy
    EnvRef ce = newEnv(env, true);
    ce->classBody = c;
    for (int tp : cd->typeParams) ce->define(tp, anyType());
    hard(execStatements(cd->body, ce));
    for (auto& v : ce->vars) {
        if (std::find(cd->typeParams.begin(), cd->typeParams.end(), v.name) != cd->typeParams.end()) continue;
        if (isKind(v.v, Kind::Function)) {
            auto* f = as<FunctionObj>(v.v);
            if (!f->owner) f->owner = c;
            for (auto& ov : f->overloads) if (!as<FunctionObj>(ov)->owner) as<FunctionObj>(ov)->owner = c;
            if (c->flavor == ClassFlavor::Interface) c->interfaceMethods.push_back(v.name);
        }
        if (isKind(v.v, Kind::Property)) {
            auto* p = as<PropertyObj>(v.v);
            for (Value* acc : {&p->getter, &p->setter})
                if (isKind(*acc, Kind::Function) && !as<FunctionObj>(*acc)->owner) as<FunctionObj>(*acc)->owner = c;
        }
        c->attrs[v.name] = v.v;
    }
    // pola z klas bazowych są dziedziczone w kolejności MRO (bazy najpierw)
    if (!c->bases.empty()) {
        std::vector<FieldInfo> all;
        for (auto it = c->mro.rbegin(); it != c->mro.rend(); ++it) {
            if (*it == c) continue;
            for (auto& f : (*it)->fields) {
                bool dup = false;
                for (auto& g : all) if (g.name == f.name) dup = true;
                if (!dup) all.push_back(f);
            }
        }
        for (auto& f : c->fields) {
            bool dup = false;
            for (auto& g : all) if (g.name == f.name) { g = f; dup = true; }
            if (!dup) all.push_back(f);
        }
        c->fields = all;
    }
    if (c->flavor == ClassFlavor::Enum) {
        int64_t next = 0;
        static int nm = N("name"), val = N("value");
        for (auto& vd : cd->variants) {
            if (vd.arity == 0) {
                auto inst = makeObj<InstanceObj>(c, co);
                Value value = vd.value ? eval(vd.value, env) : Value::integer(next);
                if (value.isInt()) next = value.i + 1;
                inst->setField(nm, mkStr(nameOf(vd.name)));
                inst->setField(val, value);
                Value m = Value::obj(inst);
                c->attrs[vd.name] = m;
                c->enumMembers.push_back(m);
            } else {
                auto vc = makeObj<ClassObj>(nameOf(vd.name));
                vc->flavor = ClassFlavor::Variant;
                vc->bases.push_back(c);
                vc->baseRefs.push_back(co);
                vc->variantArity = vd.arity;
                vc->enumOwner = c;
                vc->mro.push_back(vc.get());
                for (ClassObj* m : c->mro) vc->mro.push_back(m);
                for (int i = 0; i < vd.arity; i++) {
                    FieldInfo fi; fi.name = intern("_" + std::to_string(i));
                    fi.type = i < (int)vd.types.size() ? vd.types[i] : nullptr;
                    vc->fields.push_back(fi);
                }
                vc->defEnv = env;
                c->attrs[vd.name] = Value::obj(vc);
            }
        }
    }
    Value cv = Value::obj(co);
    for (auto it = cd->decorators.rbegin(); it != cd->decorators.rend(); ++it) {
        Value dec = eval(*it, env), at;
        if (asAttribute(dec, at)) { c->attributes.insert(c->attributes.begin(), at); continue; }
        cv = call1(dec, cv);
    }
    c->anyAccess = !c->memberAccess.empty();
    for (ClassObj* b : c->bases) if (b->anyAccess) c->anyAccess = true;
    env->define(cd->nameId, cv);
}

Value Interp::instantiateE(ClassObj* c, const Ref& cref, Args& a) {
    if (c->ctor) return c->ctor(*this, Value::obj(cref), a);
    if (c->flavor == ClassFlavor::Interface) raise("TypeError", "nie można utworzyć instancji interfejsu '" + c->name + "'");
    // Box(5) -> Box<int>: parametry typu wnioskowane z argumentów konstruktora (jak w C# dla metod)
    if (!c->typeParams.empty() && !c->genericBase && (c->flavor == ClassFlavor::Class || c->flavor == ClassFlavor::Struct)) {
        Value spec = inferCtorTypes(c, cref, a);
        if (isKind(spec, Kind::Class)) return instantiateE(as<ClassObj>(spec), spec.o, a);
    }
    if (c->flavor == ClassFlavor::Enum) {
        if (a.pos.size() != 1) raise("TypeError", c->name + "(wartość) wymaga jednego argumentu");
        static int val = N("value"), nm = N("name");
        for (auto& m : c->enumMembers) {
            auto* inst = as<InstanceObj>(m);
            if (equals(*inst->field(val), a.pos[0])) return m;
            if (isKind(a.pos[0], Kind::Str) && equals(*inst->field(nm), a.pos[0])) return m;
        }
        raise("ValueError", repr(a.pos[0]) + " nie jest wartością " + c->name);
    }
    if (c->flavor == ClassFlavor::Class || c->flavor == ClassFlavor::Struct) {
        // klasa implementująca interfejs musi mieć wszystkie jego metody abstrakcyjne (sprawdzane raz na klasę)
        if (!c->complete) {
            std::string missing;
            for (ClassObj* b : c->mro) {
                if (b->flavor != ClassFlavor::Interface) continue;
                for (int m : b->interfaceMethods) {
                    const Value* impl = c->lookup(m);
                    if (impl && isKind(*impl, Kind::Function) && as<FunctionObj>(*impl)->decl->noBody && missing.find("'" + nameOf(m) + "'") == std::string::npos)
                        missing += (missing.empty() ? "" : ", ") + std::string("'") + nameOf(m) + "' (" + b->name + ")";
                }
            }
            if (!missing.empty())
                raise("TypeError", "nie można utworzyć obiektu klasy '" + c->name + "' — brak implementacji metod abstrakcyjnych: " + missing);
            c->complete = true;
        }
    }
    auto inst = makeObj<InstanceObj>(c, cref);
    Value self = Value::obj(inst);
    if (c->flavor == ClassFlavor::Variant) {
        if (a.pos.size() != (size_t)c->variantArity || !a.kw.empty())
            raise("TypeError", c->name + " oczekuje " + std::to_string(c->variantArity) + " argumentów");
        for (int i = 0; i < c->variantArity; i++) {
            Value v = a.pos[i];
            if (c->fields[i].type) {
                std::string what = (c->enumOwner ? c->enumOwner->name + "." : std::string()) + c->name +
                                   (c->variantArity > 1 ? " (argument " + std::to_string(i + 1) + ")" : std::string());
                v = coerce(v, c->fields[i].type, c->defEnv, what.c_str());
            }
            inst->setField(c->fields[i].name, v);
        }
        return self;
    }
    EnvRef tenv = classTypeEnv(c);   // defEnv + parametry typu (Box<int>: T = int)
    // wartości domyślne pól
    for (auto& f : c->fields) {
        if (f.deflt) {
            Value dv = eval(f.deflt, tenv);
            if (f.type) dv = coerce(dv, f.type, tenv, nameOf(f.name).c_str());
            inst->setField(f.name, dv);
        }
        else if (c->flavor == ClassFlavor::Struct || f.type) {
            if (c->flavor == ClassFlavor::Struct) inst->setField(f.name, zeroValue(f.type));
        }
    }
    static int init = N("__init__");
    const Value* ini = c->lookup(init);
    if (c->builtinBase) {   // class X(list): wartość typu wbudowanego wewnątrz obiektu
        static int wid = N("__wartosc__");
        Args none;
        if (ini) inst->setField(wid, hard(c->builtinBase->ctor(*this, Value(), none)));
        else {
            inst->setField(wid, hard(c->builtinBase->ctor(*this, Value(), a)));
            return self;
        }
    }
    if (ini) {
        if (isKind(*ini, Kind::Function)) {
            if (callFunctionE(as<FunctionObj>(*ini), a, &self).isErr()) return Value::err();
        } else if (isKind(*ini, Kind::Builtin)) {
            if (as<BuiltinObj>(*ini)->fn(*this, self, a).isErr()) return Value::err();
        }
        return self;
    }
    // automatyczny konstruktor (struct / klasa z polami)
    if (!c->fields.empty()) {
        if (a.pos.size() > c->fields.size()) raise("TypeError", c->name + "() przyjmuje co najwyżej " + std::to_string(c->fields.size()) + " argumentów");
        for (size_t i = 0; i < a.pos.size(); i++) {
            Value v = a.pos[i];
            if (c->fields[i].type) v = coerce(v, c->fields[i].type, tenv, nameOf(c->fields[i].name).c_str());
            inst->setField(c->fields[i].name, v);
        }
        for (auto& kv : a.kw) {
            FieldInfo* fi = nullptr;
            for (auto& f : c->fields) if (f.name == kv.first) fi = &f;
            if (!fi) raise("TypeError", c->name + "() nie ma pola '" + nameOf(kv.first) + "'");
            Value v = kv.second;
            if (fi->type) v = coerce(v, fi->type, tenv, nameOf(fi->name).c_str());
            inst->setField(kv.first, v);
        }
        if (c->flavor != ClassFlavor::Struct) {
            for (auto& f : c->fields) if (!inst->field(f.name)) raise("TypeError", c->name + "() brak wartości pola '" + nameOf(f.name) + "'");
        }
        return self;
    }
    if (!a.pos.empty() || !a.kw.empty()) raise("TypeError", c->name + "() nie przyjmuje argumentów");
    return self;
}

// ======================================================================= wywołania
bool Interp::isCallable(const Value& v) {
    if (!v.isObj()) return false;
    switch (v.o->kind) {
        case Kind::Function: case Kind::Builtin: case Kind::BoundMethod: case Kind::Class: return true;
        case Kind::Instance: return findInstanceMethod(as<InstanceObj>(v), N("__call__")) != nullptr;
        default: return false;
    }
}

Value Interp::call1(const Value& f, Value x) {
    ArgsLease a;
    a.a->pos.push_back(std::move(x));
    return call(f, *a.a);
}

Value Interp::callE(const Value& f, Args& a) {
    if (!f.isObj()) raise("TypeError", "obiekt typu '" + typeName(f) + "' nie jest wywoływalny");
    switch (f.o->kind) {
        case Kind::Function: return callFunctionE(as<FunctionObj>(f), a, nullptr);
        case Kind::Builtin: {
            auto* b = as<BuiltinObj>(f);
            return b->fn(*this, b->data, a);
        }
        case Kind::BoundMethod: {
            auto* bm = as<BoundMethodObj>(f);
            if (isKind(bm->fn, Kind::Function)) return callFunctionE(as<FunctionObj>(bm->fn), a, &bm->self);
            if (isKind(bm->fn, Kind::Builtin)) return as<BuiltinObj>(bm->fn)->fn(*this, bm->self, a);
            a.pos.insert(a.pos.begin(), bm->self);
            return callE(bm->fn, a);
        }
        case Kind::Class: return instantiateE(as<ClassObj>(f), f.o, a);
        case Kind::Module: {
            auto* m = as<ModuleObj>(f);
            auto it = m->natives.find(N("__call__"));
            if (it != m->natives.end()) return callE(it->second, a);
            break;
        }
        case Kind::Instance: {
            static int c = N("__call__");
            if (findInstanceMethod(as<InstanceObj>(f), c)) return callMethodE(f, c, a);
            break;
        }
        default: break;
    }
    return fail("TypeError", "obiekt typu '" + typeName(f) + "' nie jest wywoływalny");
}

// ======================================================================= przeciążanie (8.1)
// Funkcje o tej samej nazwie zdefiniowane w tym samym zasięgu, o różnych sygnaturach, tworzą
// zestaw przeciążeń. Wywołanie wybiera wariant najlepiej pasujący do typów argumentów
// (dokładny typ > podklasa / interfejs > konwersja int -> f64 > parametr bez typu).
std::string Interp::signatureKey(FuncDecl* d, const EnvRef& env) {
    std::string k = d->isMethod ? "m(" : "f(";
    for (auto& p : d->params) {
        k += p.kind == ParamKind::Star ? "*" : p.kind == ParamKind::DStar ? "**" : "";
        if (p.kwOnly) k += nameOf(p.name) + "=";
        k += p.type ? canonType(p.type, env) : "_";
        if (p.deflt) k += "?";
        k += ",";
    }
    return k + ")";
}

Value Interp::defineFunction(FuncDecl* fd, const EnvRef& env, Value f) {
    Var* ex = env->find(fd->nameId);
    if (!ex || !isKind(ex->v, Kind::Function)) return f;
    auto* old = as<FunctionObj>(ex->v);
    if (old->closure != env) return f;
    std::vector<Value> cands = old->overloads.empty() ? std::vector<Value>{ex->v} : old->overloads;
    std::string key = signatureKey(fd, env);
    bool replaced = false;
    for (auto& c : cands)
        if (signatureKey(as<FunctionObj>(c)->decl, env) == key) { c = f; replaced = true; }
    if (!replaced) cands.push_back(f);
    if (cands.size() == 1) return f;
    auto head = makeObj<FunctionObj>(fd, env);
    head->overloads = std::move(cands);
    return Value::obj(head);
}

int Interp::argScore(const Value& v, TypeNode* t, const EnvRef& env) {
    if (!t) return 1;
    try {
        if (!checkType(v, t, env, nullptr)) return -1;
    } catch (AxThrow&) {
        return -1;
    }
    if (!t->alts.empty() || t->optional) return 2;
    const std::string& n = t->name;
    if (n == "any" || n == "dyn" || n == "object" || n == "Any") return 1;
    if ((n == "f16" || n == "bf16" || n == "f32" || n == "f64" || n == "float") && !v.isFloat()) return 2;
    ClassObj* rc = resolveClass(t, env);
    if (rc && rc->flavor != ClassFlavor::Builtin) {
        ClassObj* vc = typeOf(v);
        if (vc == rc || (vc->genericBase && vc->genericBase == rc)) return 5;
        // im bliżej w hierarchii, tym lepiej
        for (size_t i = 0; i < vc->mro.size(); i++) if (vc->mro[i] == rc) return std::max(3, 5 - (int)i);
        return 3;   // interfejs (typowanie strukturalne)
    }
    return 5;
}

int Interp::overloadScore(FunctionObj* f, const std::vector<Value>& pos, Args& a) {
    FuncDecl* d = f->decl;
    const EnvRef& env = f->closure;
    size_t pi = 0;
    int score = 0;
    std::vector<bool> bound(d->params.size(), false);
    bool hasDStar = false;
    for (size_t i = 0; i < d->params.size(); i++) {
        const Param& pr = d->params[i];
        if (pr.kind == ParamKind::Star) { pi = pos.size(); bound[i] = true; continue; }
        if (pr.kind == ParamKind::DStar) { hasDStar = true; continue; }
        if (pr.kwOnly) continue;
        if (pi < pos.size()) {
            int sc = argScore(pos[pi++], pr.type, env);
            if (sc < 0) return -1;
            score += sc;
            bound[i] = true;
        }
    }
    if (pi < pos.size()) return -1;
    for (auto& kv : a.kw) {
        bool ok = false;
        for (size_t i = 0; i < d->params.size(); i++) {
            const Param& pr = d->params[i];
            if (pr.name != kv.first || pr.kind != ParamKind::Normal || pr.posOnly || bound[i]) continue;
            int sc = argScore(kv.second, pr.type, env);
            if (sc < 0) return -1;
            score += sc;
            bound[i] = ok = true;
            break;
        }
        if (!ok && !hasDStar) return -1;
    }
    for (size_t i = 0; i < d->params.size(); i++) {
        const Param& pr = d->params[i];
        if (!bound[i] && pr.kind == ParamKind::Normal && !pr.deflt) return -1;
        if (!bound[i] && pr.deflt) score -= 1;   // mniej domyślnych = lepsze dopasowanie
    }
    return score;
}

FunctionObj* Interp::resolveOverload(FunctionObj* set, Args& a, const Value* self) {
    std::vector<Value> pos;
    if (self) pos.push_back(*self);
    for (auto& v : a.pos) pos.push_back(v);
    FunctionObj* best = nullptr;
    int bestScore = -1, ties = 0;
    for (auto& c : set->overloads) {
        auto* f = as<FunctionObj>(c);
        const Value* s = f->decl->isMethod ? self : nullptr;
        int sc;
        if (s == self) sc = overloadScore(f, pos, a);
        else { std::vector<Value> p2(a.pos); sc = overloadScore(f, p2, a); }
        if (sc < 0) continue;
        if (sc > bestScore) { best = f; bestScore = sc; ties = 0; }
        else if (sc == bestScore) ties++;
    }
    auto sigs = [&]() {
        std::string out;
        for (auto& c : set->overloads) {
            FuncDecl* d = as<FunctionObj>(c)->decl;
            out += "\n    " + d->name + "(";
            bool first = true;
            for (auto& p : d->params) {
                if (d->isMethod && &p == &d->params[0]) continue;
                if (!first) out += ", ";
                first = false;
                out += nameOf(p.name) + (p.type ? ": " + canonType(p.type, set->closure, 0, true) : "");
            }
            out += ")";
        }
        return out;
    };
    std::string types;
    for (auto& v : a.pos) { if (!types.empty()) types += ", "; types += typeName(v); }
    if (!best) raise("TypeError", "brak wariantu " + set->decl->name + "(" + types + ") pasującego do argumentów; dostępne:" + sigs());
    if (ties) raise("TypeError", "niejednoznaczne wywołanie " + set->decl->name + "(" + types + "); pasuje kilka wariantów:" + sigs());
    return best;
}

// Wznawia generator do następnego yield. false = generator się zakończył.
int Interp::genNextE(GeneratorObj* g, const Value& sent, Value& out) {
    if (g->finished) return 0;
    if (g->running) { (void)fail("ValueError", "generator '" + g->name + "' już się wykonuje"); return -1; }
    if (!g->co) return genStep(g, sent, out);
    auto restore = [](auto& stack, auto& saved) {      // stos wykonania generatora wraca na wierzch bieżącego
        for (auto& x : saved) stack.push_back(std::move(x));
        saved.clear();
    };
    auto save = [](auto& stack, auto& saved, size_t base) {
        for (size_t i = base; i < stack.size(); i++) saved.push_back(std::move(stack[i]));
        while (stack.size() > base) stack.pop_back();
    };
    const size_t fb = frames.size(), db = deferStack.size(), hb = handling.size();
    restore(frames, g->frames); restore(deferStack, g->defers); restore(handling, g->handling);
    const int sl = curLine, slab = sigLabel;
    const std::string* sf = curFile;
    Value sr = std::move(retVal);
    const Sig ss = sig;
    g->sent = sent;
    g->running = true;
    genStack.push_back(g);
    coResume(g->co.get());
    genStack.pop_back();
    g->running = false;
    save(frames, g->frames, fb); save(deferStack, g->defers, db); save(handling, g->handling, hb);
    curLine = sl; curFile = sf; retVal = std::move(sr); sig = ss; sigLabel = slab;
    if (!g->co->done) { out = std::move(g->current); g->current = Value(); return 1; }
    g->finished = true;
    g->frames.clear(); g->defers.clear(); g->handling.clear();
    auto e = std::move(g->co->error);       // exit() i błędy wewnętrzne
    g->co->error = nullptr;
    if (e) std::rethrow_exception(e);
    if (g->error.isErr()) return 0;
    pending = std::move(g->error);
    g->error = Value::err();
    return -1;
}

Value Interp::callFunctionE(FunctionObj* f, Args& a, const Value* self) {
    if (!f->overloads.empty()) {
        FunctionObj* g = resolveOverload(f, a, self);
        return callFunctionE(g, a, g->decl->isMethod ? self : nullptr);
    }
    FuncDecl* d = f->decl;
    if (d->noBody) {
        if (d->isExtern) {
            if (!a.kw.empty()) raise("TypeError", "funkcja zewnętrzna '" + d->name + "' przyjmuje tylko argumenty pozycyjne");
            return ffiCall(*this, d, a.pos);
        }
        raise("NotImplementedError", "metoda abstrakcyjna '" + d->name + "' nie ma implementacji");
    }
    if (d->vmState != 2 && a.kw.empty() && a.pos.size() + (self ? 1 : 0) == d->params.size() && d->params.size() <= 8 && plainFunction(f)) {
        Value argv[8];
        size_t i = 0;
        if (self) argv[i++] = *self;
        for (auto& v : a.pos) argv[i++] = v;
        if (VmCode* c = vmReady(*this, f, argv)) { const Ptr<FunctionObj> keep(f); return vmCall(*this, f, c, argv); }
    }
    EnvRef env = newEnv(f->closure, true);
    env->fn = d;
    env->ownerClass = f->owner;
    static const TypeBindings noBindings;
    const TypeBindings& tb = self && isKind(*self, Kind::Instance) ? classBindings(as<InstanceObj>(*self)->cls) : noBindings;
    if (a.kw.empty() && a.pos.size() + (self ? 1 : 0) == d->params.size() && plainFunction(f) && bindingsOk(tb, d)) {
        size_t i = 0;
        for (auto& b : tb) env->add(b.first, b.second);
        if (self) env->add(d->params[i++].name, *self);
        for (auto& v : a.pos) env->add(d->params[i++].name, v);
        return finishSimpleE(f, env, tb.size());
    }
    if (d->hasYield && a.kw.empty() && a.pos.size() + (self ? 1 : 0) == d->params.size() && f->typeBindings.empty() &&
        genSupported(d) && d->genPlain && bindingsOk(tb, d)) {
        for (auto& b : tb) env->add(b.first, b.second);
        size_t i = 0;
        auto bind = [&](const Value& v) {
            const Param& p = d->params[i++];
            if (!p.type) { env->add(p.name, v); return; }
            Value x = v;
            if (!coerceFast(x, p.type)) x = coerce(x, p.type, env, nameOf(p.name).c_str());
            env->add(p.name, std::move(x));
        };
        if (self) bind(*self);
        for (auto& v : a.pos) bind(v);
        auto g = makeObj<GeneratorObj>();
        g->name = d->name;
        genStart(g.get(), Ptr<FunctionObj>(f), env, self ? *self : a.pos.empty() ? Value() : a.pos[0]);
        return Value::obj(g);
    }
    if (plainFunction(f) && tb.empty() && a.pos.size() + (self ? 1 : 0) <= d->params.size()) {
        // argumenty nazwane i stałe wartości domyślne; każdy błąd (brak, powtórzenie) zgłasza kod ogólny niżej
        const size_t np = a.pos.size() + (self ? 1 : 0), n = d->params.size();
        size_t usedKw = 0;
        bool ok = true;
        for (size_t i = np; i < n && ok; i++) {
            const Param& p = d->params[i];
            if (!p.posOnly && a.getKw(p.name)) { usedKw++; continue; }
            ok = p.deflt && (p.deflt->k == NK::Int || p.deflt->k == NK::Float || p.deflt->k == NK::Str || p.deflt->k == NK::True ||
                             p.deflt->k == NK::False || p.deflt->k == NK::None);
        }
        if (ok && usedKw == a.kw.size()) {
            size_t i = 0;
            if (self) env->add(d->params[i++].name, *self);
            for (auto& v : a.pos) env->add(d->params[i++].name, v);
            for (; i < n; i++) {
                const Param& p = d->params[i];
                const Value* kv = p.posOnly ? nullptr : a.getKw(p.name);
                env->add(p.name, kv ? *kv : eval(p.deflt, env));
            }
            if (d->vmState != 2 && n && n <= 8) {
                Value argv[8];
                for (size_t k = 0; k < n; k++) argv[k] = env->vars[k].v;
                if (VmCode* c = vmReady(*this, f, argv)) return vmCall(*this, f, c, argv);
            }
            return finishSimpleE(f, env, 0);
        }
    }
    // wiązanie argumentów
    std::vector<Value> pos;
    pos.reserve(a.pos.size() + 1);
    if (self) pos.push_back(*self);
    for (auto& v : a.pos) pos.push_back(v);
    // parametry typu: klasy obiektu (Box<int>: T = int) i samej funkcji (f<int> albo wnioskowane)
    if (self && isKind(*self, Kind::Instance))
        for (auto& b : classBindings(as<InstanceObj>(*self)->cls)) env->define(b.first, b.second);
    if (!d->typeParams.empty() || !f->typeBindings.empty()) bindFunctionTypes(f, pos, a, env);
    size_t pi = 0;
    std::vector<bool> bound(d->params.size(), false);
    Value starList, kwDict;
    for (size_t i = 0; i < d->params.size(); i++) {
        const Param& pr = d->params[i];
        if (pr.kind == ParamKind::Star) {
            std::vector<Value> rest;
            while (pi < pos.size()) rest.push_back(pos[pi++]);
            env->define(pr.name, mkTuple(rest));
            bound[i] = true;
            continue;
        }
        if (pr.kind == ParamKind::DStar) continue;
        if (pr.kwOnly) continue;
        if (pi < pos.size()) {
            Value v = pos[pi++];
            if (pr.type) v = coerce(v, pr.type, env, nameOf(pr.name).c_str());
            env->define(pr.name, v);
            bound[i] = true;
        }
    }
    if (pi < pos.size())
        raise("TypeError", d->name + "() przyjmuje " + std::to_string(d->params.size() - (self ? 1 : 0)) +
                           " argumentów pozycyjnych, podano " + std::to_string(pos.size() - (self ? 1 : 0)));
    Value extraKw;
    for (auto& kv : a.kw) {
        bool ok = false;
        for (size_t i = 0; i < d->params.size(); i++) {
            const Param& pr = d->params[i];
            if (pr.name == kv.first && pr.kind == ParamKind::Normal && !pr.posOnly) {
                if (bound[i]) raise("TypeError", d->name + "() otrzymało wiele wartości dla argumentu '" + nameOf(kv.first) + "'");
                Value v = kv.second;
                if (pr.type) v = coerce(v, pr.type, env, nameOf(pr.name).c_str());
                env->define(pr.name, v);
                bound[i] = true;
                ok = true;
                break;
            }
        }
        if (!ok) {
            if (extraKw.isNone()) {
                bool hasD = false;
                for (auto& pr : d->params) if (pr.kind == ParamKind::DStar) hasD = true;
                if (!hasD) raise("TypeError", d->name + "() nie przyjmuje argumentu nazwanego '" + nameOf(kv.first) + "'");
                extraKw = mkDict();
            }
            as<DictObj>(extraKw)->set(mkStr(nameOf(kv.first)), kv.second);
        }
    }
    for (size_t i = 0; i < d->params.size(); i++) {
        const Param& pr = d->params[i];
        if (pr.kind == ParamKind::DStar) { env->define(pr.name, extraKw.isNone() ? mkDict() : extraKw); continue; }
        if (bound[i] || pr.kind == ParamKind::Star) continue;
        if (pr.deflt) {
            // wartości domyślne obliczane przy każdym wywołaniu (inaczej niż w Pythonie)
            Value v = eval(pr.deflt, env);
            if (pr.type) v = coerce(v, pr.type, env, nameOf(pr.name).c_str());
            env->define(pr.name, v);
        } else {
            raise("TypeError", d->name + "() brak wymaganego argumentu '" + nameOf(pr.name) + "'");
        }
    }

    if (d->hasYield) {   // generator: ciało wykona się leniwie, przy kolejnych next()
        auto g = makeObj<GeneratorObj>();
        g->name = d->name;
        Ptr<FunctionObj> fc(f);
        Value selfV = self ? *self : (pos.empty() ? Value() : pos[0]);
        if (genSupported(d)) { genStart(g.get(), fc, env, selfV); return Value::obj(g); }
        GeneratorObj* gp = g.get();
        g->co = std::make_shared<Coroutine>([this, gp, fc, env, selfV, d]() {
            const size_t base = frames.size();
            frames.push_back(Frame{fc.get(), selfV, curLine, curFile});
            curFile = env->file;
            bool failed = false;
            try {
                if (d->exprBody) failed = evalE(d->body, env).isErr();
                else {
                    Sig r = execBlock(d->body, env, false);
                    if (r == Sig::Break || r == Sig::Continue) raise("SyntaxError", "'break'/'continue' poza pętlą");
                    failed = r == Sig::Raise;
                }
            } catch (ControlSignal&) {
            } catch (AxThrow& ex) {
                pending = ex.exc;
                failed = true;
            }
            if (failed) gp->error = std::move(pending);
            frames.resize(base);
        });
        return Value::obj(g);
    }
    Value selfV = self ? *self : (pos.empty() ? Value() : pos[0]);
    if (d->isAsync) {   // funkcja async: ciało działa jako zadanie planisty (do pierwszego await — od razu)
        auto fc = makeObj<FunctionObj>(*f);
        fc->overloads.clear();
        return schedSpawn(*this, [this, fc, env, selfV, d]() { return hard(runFunctionBodyE(fc.get(), d, env, selfV)); }, d->name);
    }
    return runFunctionBodyE(f, d, env, selfV);
}

namespace {
double profNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
struct ProfGuard {
    Interp& I;
    Interp::ProfEntry* e = nullptr;
    double t0 = 0;
    ProfGuard(Interp& in, FunctionObj* f, FuncDecl* d, const std::string* file) : I(in) {
        if (!I.profiling) return;
        e = &I.prof[d];
        if (e->calls == 0 && e->name.empty()) {
            e->name = (f->owner ? f->owner->name + "." : (!d->extendType.empty() ? d->extendType + "." : std::string())) + d->name;
            e->file = file ? *file : "";
            e->line = d->line;
        }
        e->active++;
        I.profChild.push_back(0);
        t0 = profNow();
    }
    ~ProfGuard() {
        if (!e) return;
        double el = profNow() - t0;
        double child = I.profChild.back();
        I.profChild.pop_back();
        e->calls++;
        e->self += el - child;
        if (--e->active == 0) e->total += el;   // rekurencja: czas liczony raz (najbardziej zewnętrzne wywołanie)
        if (!I.profChild.empty()) I.profChild.back() += el;
    }
};
} // namespace

void Interp::profReport(size_t top, const std::string& sortBy) {
    std::vector<const ProfEntry*> v;
    double sumSelf = 0;
    for (auto& kv : prof) { v.push_back(&kv.second); sumSelf += kv.second.self; }
    std::sort(v.begin(), v.end(), [&](const ProfEntry* a, const ProfEntry* b) {
        if (sortBy == "calls") return a->calls > b->calls;
        if (sortBy == "self") return a->self > b->self;
        return a->total > b->total;
    });
    std::fflush(stdout);
    std::fprintf(stderr, "\n%s\n", L("Profil (czasy w ms; całkowity = z wywołaniami zagnieżdżonymi, własny = bez nich):",
                                     "Profile (times in ms; total = including nested calls, self = excluding them):"));
    std::fprintf(stderr, "%10s %12s %12s %8s %10s  %s\n", L("wywołania", "calls"), L("całkowity", "total"), L("własny", "self"), "%", L("ms/wyw.", "ms/call"), L("funkcja", "function"));
    size_t n = 0;
    for (auto* e : v) {
        if (n++ >= top) break;
        std::string where = e->file;
        size_t sl = where.find_last_of("/\\");
        if (sl != std::string::npos) where = where.substr(sl + 1);
        std::fprintf(stderr, "%10lld %12.3f %12.3f %7.1f%% %10.4f  %s (%s:%d)\n", (long long)e->calls, e->total * 1000, e->self * 1000,
                     sumSelf > 0 ? 100.0 * e->self / sumSelf : 0.0, e->calls ? e->total * 1000 / (double)e->calls : 0.0, e->name.c_str(), where.c_str(), e->line);
    }
    if (v.size() > top) std::fprintf(stderr, "... %s %zu %s\n", L("i", "and"), v.size() - top, L("innych funkcji (--top N)", "more functions (--top N)"));
}

[[noreturn]] AX_NOINLINE static void raiseLoopCtl(Interp& I) { I.raise("SyntaxError", "'break'/'continue' poza pętlą"); }
AX_NOINLINE static Value coerceResult(Interp& I, const Value& v, FuncDecl* d, const EnvRef& env) {
    return I.coerce(v, d->ret, env, ("wynik " + d->name).c_str());
}

Value Interp::runFunctionBodyE(FunctionObj* f, FuncDecl* d, const EnvRef& env, const Value& selfV) {
    ProfGuard pg(*this, f, d, env->file);
    frames.push_back(Frame{f, selfV, curLine, curFile});
    checkRecursion();
    const std::string* savedFile = curFile;
    int savedLine = curLine;
    curFile = env->file;
    Value result;
    try {
        if (d->exprBody) {
            try {
                result = evalE(d->body, env);
            } catch (ControlSignal& cs) {
                if (cs.sig != Sig::Return) raiseLoopCtl(*this);
                result = retVal;
            }
        } else {
            Sig r = execBlock(d->body, env, false);
            if (r == Sig::Return) result = std::move(retVal);
            else if (r == Sig::Raise) result = Value::err();
            else if (r == Sig::Break || r == Sig::Continue) raiseLoopCtl(*this);
            retVal = Value();
        }
    } catch (AxThrow& ex) {
        result = failWith(ex.exc);
    } catch (...) {
        frames.pop_back();
        curFile = savedFile;
        curLine = savedLine;
        throw;
    }
    frames.pop_back();
    curFile = savedFile;
    curLine = savedLine;
    if (result.isErr()) { addTrace(pending, savedFile, savedLine, d); return result; }
    if (d->ret && !coerceFast(result, d->ret)) result = coerceResult(*this, result, d, env);
    return result;
}

// Zasięg wywołania ma już wszystkie argumenty: sprawdzenie typów i ciało funkcji.
Value Interp::finishSimpleE(FunctionObj* f, const EnvRef& ne, size_t off) {   // off: zmienne przed argumentami (T)
    FuncDecl* d = f->decl;
    for (size_t i = 0; i < d->params.size(); i++) {
        TypeNode* t = d->params[i].type;
        if (t && !coerceFast(ne->vars[off + i].v, t)) {
            Value v = coerce(ne->vars[off + i].v, t, ne, nameOf(d->params[i].name).c_str());
            ne->vars[off + i].v = std::move(v);
        }
    }
    static const Value none;
    if (!profiling && !hasDefer(d->body)) {      // jak runFunctionBodyE, bez pomiarów i bloków defer
        frames.push_back(Frame{f, d->params.empty() ? none : ne->vars[off].v, curLine, curFile});
        const std::string* savedFile = curFile;
        const int savedLine = curLine;
        curFile = ne->file;
        Value result;
        Sig r = Sig::Return;
        try {
            checkRecursion();
            if (d->exprBody) {
                result = evalE(d->body, ne);
                if (result.isErr()) r = Sig::Raise;
            } else {
                r = execStatements(d->body, ne);
                if (r == Sig::Return) result = std::move(retVal);
                else if (r == Sig::Break || r == Sig::Continue) raiseLoopCtl(*this);
            }
        } catch (AxThrow& ex) {
            pending = ex.exc;
            r = Sig::Raise;
        } catch (ControlSignal& cs) {      // tylko exprBody: return w bloku wyrażenia
            if (cs.sig != Sig::Return) { (void)fail("SyntaxError", "'break'/'continue' poza pętlą"); r = Sig::Raise; }
            else result = std::move(retVal);
        } catch (...) {
            frames.pop_back();
            curFile = savedFile;
            curLine = savedLine;
            throw;
        }
        frames.pop_back();
        curFile = savedFile;
        curLine = savedLine;
        if (r == Sig::Raise) { addTrace(pending, savedFile, savedLine, d); return Value::err(); }
        if (d->ret && !coerceFast(result, d->ret)) return coerceResult(*this, result, d, ne);
        return result;
    }
    return runFunctionBodyE(f, d, ne, d->params.empty() ? none : ne->vars[off].v);
}

Value Interp::callSimpleE(FunctionObj* f, Node* callNode, const EnvRef& env, const Value* self, int accessName) {
    FuncDecl* d = f->decl;
    if (d->vmState != 2 && d->params.size() <= 8) {       // maszyna rejestrowa (vm.cpp): argumenty bez zasięgu
        Value argv[8];
        if (self) argv[0] = *self;
        if (d->vmState == 1 || vmReady(*this, f, argv)) {
            size_t i = self ? 1 : 0;
            for (Node* arg : callNode->list) {
                if (const Value* v = peek(*this, arg->a, env)) argv[i++] = *v;
                else { argv[i] = evalE(arg->a, env); if (argv[i++].isErr()) return Value::err(); }
            }
            curLine = callNode->line;
            if (VmCode* c = vmReady(*this, f, argv)) {
                if (self) checkNeeds(d);
                if (accessName >= 0) checkAccess(as<InstanceObj>(*self)->cls, accessName, currentClass());
                return vmCall(*this, f, c, argv);
            }
            ArgsLease a;                                  // kod nie pasuje do tego obiektu albo domknięcia
            for (size_t k = self ? 1 : 0; k < i; k++) a.a->pos.push_back(std::move(argv[k]));
            if (self) checkNeeds(d);
            if (accessName >= 0) checkAccess(as<InstanceObj>(*self)->cls, accessName, currentClass());
            return callFunctionE(f, *a.a, self);
        }
    }
    EnvRef ne = newEnv(f->closure, true);
    ne->fn = d;
    ne->ownerClass = f->owner;
    size_t i = 0, off = 0;
    if (self) {
        for (auto& b : classBindings(as<InstanceObj>(*self)->cls)) { ne->add(b.first, b.second); off++; }
        ne->add(d->params[i++].name, *self);
    }
    for (Node* arg : callNode->list) {
        const Value* v = peek(*this, arg->a, env);
        if (v) ne->add(d->params[i++].name, *v);
        else {
            Value x = evalE(arg->a, env);
            if (x.isErr()) return x;
            ne->add(d->params[i++].name, std::move(x));
        }
    }
    curLine = callNode->line;
    if (self) checkNeeds(d);
    if (accessName >= 0) checkAccess(as<InstanceObj>(*self)->cls, accessName, currentClass());
    return finishSimpleE(f, ne, off);
}

bool Interp::buildArgsE(Node* call, const EnvRef& env, Args& a) {
    for (Node* arg : call->list) {
        switch (arg->k) {
            case NK::ArgPos:
                if (const Value* v = peek(*this, arg->a, env)) a.pos.push_back(*v);
                else {
                    Value x = evalE(arg->a, env);
                    if (x.isErr()) return false;
                    a.pos.push_back(std::move(x));
                }
                break;
            case NK::ArgKw: {
                Value x = evalE(arg->a, env);
                if (x.isErr()) return false;
                a.kw.emplace_back(arg->name, std::move(x));
                break;
            }
            case NK::ArgStar: {
                Value v = evalE(arg->a, env);
                if (v.isErr()) return false;
                iterate(v, [&](const Value& x) { a.pos.push_back(x); return true; });
                break;
            }
            case NK::ArgDStar: {
                Value v = evalE(arg->a, env);
                if (v.isErr()) return false;
                if (!isKind(v, Kind::Dict)) raise("TypeError", "argument '**' musi być słownikiem");
                as<DictObj>(v)->each([&](const Value& k, const Value& x) {
                    if (!isKind(k, Kind::Str)) raise("TypeError", "klucze '**' muszą być tekstami");
                    a.kw.emplace_back(intern(as<StrObj>(k)->s), x);
                });
                break;
            }
            default: break;
        }
    }
    return true;
}

Value Interp::evalCall(Node* e, const EnvRef& env) {
    Node* callee = e->a;
    if (callee->k == NK::Name) {
        Value f;
        if (const Value* p = peek(*this, callee, env)) f = *p;     // kopia: funkcja żyje do końca wywołania
        else f = lookup(callee->name, env, callee);
        if (isKind(f, Kind::Function)) {
            auto* fo = as<FunctionObj>(f);
            if (plainArgs(e) && e->list.size() == fo->decl->params.size() && plainFunction(fo)) return callSimpleE(fo, e, env, nullptr);
        }
        ArgsLease a;
        if (!buildArgsE(e, env, *a.a)) return Value::err();
        curLine = e->line;
        return callE(f, *a.a);
    }
    static const int superName = intern("super");
    if (callee->k == NK::Attr && !(callee->a->k == NK::Call && callee->a->a->k == NK::Name && callee->a->a->name == superName)) {
        Value obj = evalE(callee->a, env);
    if (obj.isErr()) return obj;
        if (obj.isObj()) {
            Kind k = obj.o->kind;
            if (k == Kind::Instance) {
                auto* inst = as<InstanceObj>(obj);
                const Value* m = inst->field(callee->name) ? nullptr : inst->cls->lookup(callee->name);
                if (m && isKind(*m, Kind::Function)) {
                    Value keep = *m;
                    auto* fo = as<FunctionObj>(keep);
                    if (fo->decl->isMethod && plainArgs(e) && e->list.size() + 1 == fo->decl->params.size() && plainFunction(fo) &&
                        bindingsOk(classBindings(inst->cls), fo->decl))
                        return callSimpleE(fo, e, env, &obj, inst->cls->anyAccess ? callee->name : -1);
                }
            } else if (k == Kind::List || k == Kind::Dict || k == Kind::Str || k == Kind::Set || k == Kind::Tuple) {
                if (e->cacheKind != (uint8_t)k + 1) {
                    NativeFn fn;
                    if (builtinMethod(obj, callee->name, fn)) { e->cfn = (void (*)())fn; e->cacheKind = (uint8_t)k + 1; }
                }
                if (e->cacheKind == (uint8_t)k + 1) {
                    ArgsLease a;
                    if (!buildArgsE(e, env, *a.a)) return Value::err();
                    curLine = e->line;
                    return ((NativeFn)e->cfn)(*this, obj, *a.a);
                }
            }
        }
        if (callee->flag && obj.isNone()) return Value();
        ArgsLease a;
        if (!buildArgsE(e, env, *a.a)) return Value::err();
        curLine = e->line;
        return callMethodE(obj, callee->name, *a.a);
    }
    return evalCallSlow(e, env);
}

AX_NOINLINE Value Interp::superCallE(Node* callee, Args& a) {
    Frame* fr = nullptr;
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) if (it->fn && it->fn->owner) { fr = &*it; break; }
    if (!fr) raise("RuntimeError", "super() poza metodą klasy");
    ClassObj* owner = fr->fn->owner;
    Value self = fr->self;
    ClassObj* start = isKind(self, Kind::Instance) ? as<InstanceObj>(self)->cls : owner;
    auto& mro = start->mro;
    auto pos = std::find(mro.begin(), mro.end(), owner);
    if (pos == mro.end()) raise("RuntimeError", "super(): niespójna hierarchia");
    static const int conName = N("con"), initName = N("__init__");
    int target = callee->name == conName ? initName : callee->name;   // super().con(...)
    for (++pos; pos != mro.end(); ++pos) {
        if ((*pos)->flavor == ClassFlavor::Builtin && (*pos)->ctor && backing(self)) {   // super() typu wbudowanego
            if (target == initName) { *backing(self) = hard((*pos)->ctor(*this, Value(), a)); return Value(); }
            Value b = *backing(self);
            return callMethodE(b, target, a);
        }
        auto it = (*pos)->attrs.find(target);
        if (it == (*pos)->attrs.end()) continue;
        if (isKind(it->second, Kind::Function))
            return callFunctionE(as<FunctionObj>(it->second), a, as<FunctionObj>(it->second)->decl->isMethod ? &self : nullptr);
        if (isKind(it->second, Kind::Builtin)) return as<BuiltinObj>(it->second)->fn(*this, self, a);
        return callE(it->second, a);
    }
    if (target == initName) return Value();
    raise("AttributeError", "super(): brak atrybutu '" + nameOf(callee->name) + "'");
}

AX_NOINLINE Value Interp::evalCallSlow(Node* e, const EnvRef& env) {
    Node* callee = e->a;
    static int superName = N("super");
    // super().metoda(...)
    if (callee->k == NK::Attr && callee->a->k == NK::Call && callee->a->a->k == NK::Name &&
        callee->a->a->name == superName && callee->a->list.empty()) {
        Args a;
        if (!buildArgsE(e, env, a)) return Value::err();
        curLine = e->line;
        return superCallE(callee, a);
    }
    if (callee->k == NK::Attr) {
        Value obj = evalE(callee->a, env);
    if (obj.isErr()) return obj;
        if (callee->flag && obj.isNone()) return Value();
        Args a;
        if (!buildArgsE(e, env, a)) return Value::err();
        curLine = e->line;
        return callMethodE(obj, callee->name, a);
    }
    Value f = evalE(callee, env);
    if (f.isErr()) return f;
    Args a;
    if (!buildArgsE(e, env, a)) return Value::err();
    curLine = e->line;
    return callE(f, a);
}

const Value* Interp::findInstanceMethod(InstanceObj* inst, int name) {
    return inst->cls->lookup(name);
}

bool Interp::hasMethod(const Value& v, int name) {
    if (isKind(v, Kind::Instance)) return findInstanceMethod(as<InstanceObj>(v), name) != nullptr;
    return false;
}

Value Interp::callMethodE(const Value& obj, int name, Args& a) {
    if (obj.isObj()) {
        switch (obj.o->kind) {
            case Kind::Instance: {
                auto* inst = as<InstanceObj>(obj);
                if (inst->cls->anyAccess) checkAccess(inst->cls, name, currentClass());
                if (Value* fv = inst->field(name)) return callE(*fv, a);
                if (const Value* m = inst->cls->lookup(name)) {
                    if (isKind(*m, Kind::Property)) { Value pv = getAttrE(obj, name); if (pv.isErr()) return pv; return callE(pv, a); }
                    if (isKind(*m, Kind::Function)) checkNeeds(as<FunctionObj>(*m)->decl);
                    if (isKind(*m, Kind::Function))
                        return callFunctionE(as<FunctionObj>(*m), a, as<FunctionObj>(*m)->decl->isMethod ? &obj : nullptr);
                    if (isKind(*m, Kind::Builtin)) return as<BuiltinObj>(*m)->fn(*this, obj, a);
                    return callE(*m, a);
                }
                if (Value* b = backing(obj)) { Value bb = *b; return callMethodE(bb, name, a); }   // metody typu wbudowanego
                break;
            }
            case Kind::Class: {
                auto* c = as<ClassObj>(obj);
                if (c->anyAccess) checkAccess(c, name, currentClass());
                if (const Value* m = c->lookup(name)) return callE(classMember(c, *m), a);
                break;
            }
            case Kind::Module: {
                Value f = getAttrE(obj, name);
    if (f.isErr()) return f;
                return callE(f, a);
            }
            default: break;
        }
    }
    NativeFn fn;
    if (builtinMethod(obj, name, fn)) return fn(*this, obj, a);
    bool found = false;
    Value r = queryMethod(obj, name, a, found);
    if (found) return r;
    Value f = getAttrE(obj, name);
    if (f.isErr()) return f;
    return callE(f, a);
}

// ======================================================================= atrybuty
bool Interp::tryGetAttrE(const Value& obj, int name, Value& out) {
    static int nameAttr = N("__name__"), classAttr = N("__class__");
    if (obj.isObj()) {
        switch (obj.o->kind) {
            case Kind::Instance: {
                auto* inst = as<InstanceObj>(obj);
                if (inst->cls->anyAccess) checkAccess(inst->cls, name, currentClass());
                if (Value* f = inst->field(name)) { out = *f; return true; }
                if (const Value* m = inst->cls->lookup(name)) {
                    if (isKind(*m, Kind::Property)) {
                        out = propertyGetE(*m, obj);
                        return true;
                    }
                    if (isKind(*m, Kind::Function)) checkNeeds(as<FunctionObj>(*m)->decl);
                    if ((isKind(*m, Kind::Function) && as<FunctionObj>(*m)->decl->isMethod) || isKind(*m, Kind::Builtin))
                        out = Value::obj(makeObj<BoundMethodObj>(obj, *m));
                    else out = *m;
                    return true;
                }
                if (name == classAttr) { out = Value::obj(inst->clsRef); return true; }
                if (Value* b = backing(obj)) return tryGetAttrE(*b, name, out);
                break;
            }
            case Kind::Class: {
                auto* c = as<ClassObj>(obj);
                if (c->anyAccess && c->lookup(name)) checkAccess(c, name, currentClass());
                if (const Value* m = c->lookup(name)) { out = classMember(c, *m); return true; }
                if (name == nameAttr) { out = mkStr(c->name); return true; }
                break;
            }
            case Kind::Module: {
                auto* m = as<ModuleObj>(obj);
                auto it = m->natives.find(name);
                if (it != m->natives.end()) {
                    out = it->second;
                    if (isKind(out, Kind::Builtin)) {
                        uint8_t nd = as<BuiltinObj>(out)->needs;
                        if (nd & ~callerNeeds()) needsError(nd, m->name + "." + nameOf(name));
                    }
                    return true;
                }
                if (m->env) if (Var* v = m->env->find(name)) {
                    out = v->v;
                    if (isKind(out, Kind::Function)) checkNeeds(as<FunctionObj>(out)->decl);
                    return true;
                }
                if (name == nameAttr) { out = mkStr(m->name); return true; }
                break;
            }
            case Kind::Tuple: {
                auto* t = as<TupleObj>(obj);
                for (size_t i = 0; i < t->names.size(); i++) if (t->names[i] == name) { out = t->items[i]; return true; }
                break;
            }
            case Kind::Group: {
                static int key = N("key"), items = N("items");
                if (name == key) { out = as<GroupObj>(obj)->key; return true; }
                if (name == items) { out = mkList(as<GroupObj>(obj)->items); return true; }
                break;
            }
            case Kind::Range: {
                auto* r = as<RangeObj>(obj);
                if (name == N("start")) { out = Value::integer(r->start); return true; }
                if (name == N("stop")) { out = Value::integer(r->stop); return true; }
                if (name == N("step")) { out = Value::integer(r->step); return true; }
                break;
            }
            case Kind::Function: {
                if (name == nameAttr) { out = mkStr(as<FunctionObj>(obj)->decl->name); return true; }
                break;
            }
            case Kind::Builtin: {
                if (name == nameAttr) { out = mkStr(as<BuiltinObj>(obj)->name); return true; }
                break;
            }
            case Kind::Complex:
                if (complexAttr(*this, obj, name, out)) return true;
                break;
            case Kind::Matrix:
                if (matrixAttr(*this, obj, name, out)) return true;
                break;
            case Kind::Task: {
                if (name == N("name")) { out = mkStr(as<TaskObj>(obj)->name); return true; }
                break;
            }
            default: break;
        }
    }
    NativeFn fn;
    if (builtinMethod(obj, name, fn)) {
        auto b = makeObj<BuiltinObj>(nameOf(name), fn);
        out = Value::obj(makeObj<BoundMethodObj>(obj, Value::obj(b)));
        return true;
    }
    if (!extensions.empty()) {   // metody rozszerzające (metody własne typu mają pierwszeństwo)
        std::string tn = typeName(obj);
        size_t lt = tn.find('<');
        if (lt != std::string::npos) tn.resize(lt);
        auto it = extensions.find(tn);
        if (it == extensions.end() && obj.isObj() && obj.o->kind == Kind::Instance) {   // także dla klas bazowych
            for (ClassObj* c : as<InstanceObj>(obj)->cls->mro) if ((it = extensions.find(c->name)) != extensions.end() && it->second.count(name)) break;
        }
        if (it != extensions.end()) {
            auto m = it->second.find(name);
            if (m != it->second.end()) { out = Value::obj(makeObj<BoundMethodObj>(obj, m->second)); return true; }
        }
    }
    return false;
}

Value Interp::propertyGetE(const Value& prop, const Value& self) {
    const Value& g = as<PropertyObj>(prop)->getter;
    if (isKind(g, Kind::Builtin)) { Args a; return as<BuiltinObj>(g)->fn(*this, self, a); }      // klasy natywne (tensor)
    return callAccessorE(as<FunctionObj>(g), self, nullptr);
}
Value Interp::callAccessorE(FunctionObj* f, const Value& self, const Value* arg) {
    checkNeeds(f->decl);
    auto& params = f->decl->params;
    if (params.size() == (arg ? 2u : 1u) && plainFunction(f)) {
        Value argv[2] = {self, arg ? *arg : Value()};
        if (VmCode* c = vmReady(*this, f, argv)) { const Ptr<FunctionObj> keep(f); return vmCall(*this, f, c, argv); }
    }
    const TypeBindings& tb = classBindings(as<InstanceObj>(self)->cls);
    if (params.size() == (arg ? 2u : 1u) && plainFunction(f) && bindingsOk(tb, f->decl)) {
        EnvRef env = newEnv(f->closure, true);
        env->fn = f->decl;
        env->ownerClass = f->owner;
        for (auto& b : tb) env->add(b.first, b.second);
        env->add(params[0].name, self);
        if (arg) env->add(params[1].name, *arg);
        return finishSimpleE(f, env, tb.size());
    }
    Value keep = self;
    ArgsLease a;
    if (arg) a.a->pos.push_back(*arg);
    return callFunctionE(f, *a.a, &keep);
}

Value Interp::getAttrE(const Value& obj, int name) {
    Value out;
    if (tryGetAttrE(obj, name, out)) return out;
    // metody zapytań na dowolnym obiekcie iterowalnym
    struct Probe {};
    if (obj.isObj()) {
        Args dummy;
        bool iterableKind = true;
        switch (obj.o->kind) {
            case Kind::Instance: case Kind::Class: case Kind::Module: case Kind::Function:
            case Kind::Builtin: case Kind::BoundMethod: iterableKind = false; break;
            default: break;
        }
        if (iterableKind) {
            static const char* qnames[] = {
                "where", "select", "select_many", "order_by", "order_by_desc", "then_by", "then_by_desc",
                "distinct", "distinct_by", "take", "skip", "take_while", "skip_while", "take_last", "skip_last",
                "group_by", "join", "group_join", "left_join", "union", "intersect", "difference", "concat",
                "zip", "chunk", "window", "flatten", "any", "all", "contains", "first", "first_or", "last",
                "last_or", "single", "single_or", "element_at", "count", "sum", "min", "max", "min_by",
                "max_by", "average", "aggregate", "to_list", "to_set", "to_dict", "to_tuple", "to_lookup",
                "for_each", "par", "seq", "ordered", "unordered", "with_cancel", "cache", "of_type", "enumerate",
                "reverse", nullptr
            };
            for (int i = 0; qnames[i]; i++) {
                if (name == intern(qnames[i])) {
                    // metoda związana: wywołanie przekierowujemy przez callMethod
                    auto b = makeObj<BuiltinObj>(qnames[i], [](Interp& I, Value self, Args& a) -> Value {
                        auto* t = as<TupleObj>(self);
                        bool found = false;
                        Value r = I.queryMethod(t->items[0], (int)t->items[1].i, a, found);
                        return r;
                    });
                    b->data = mkTuple({obj, Value::integer(name)});
                    return Value::obj(b);
                }
            }
        }
    }
    return fail("AttributeError", "obiekt typu '" + typeName(obj) + "' nie ma atrybutu '" + nameOf(name) + "'");
}

void Interp::setAttr(const Value& obj, int name, const Value& v) {
    if (isKind(obj, Kind::Instance)) {
        auto* inst = as<InstanceObj>(obj);
        if (inst->cls->flavor == ClassFlavor::Enum || inst->cls->flavor == ClassFlavor::Variant)
            raise("TypeError", "wartości enum są niemutowalne");
        ClassObj* c = inst->cls;
        if (c->anyAccess) checkAccess(c, name, currentClass());
        if (!inst->field(name)) {
            if (const Value* m = c->lookup(name)) {
                if (isKind(*m, Kind::Property)) {
                    auto* p = as<PropertyObj>(*m);
                    if (!isKind(p->setter, Kind::Function))
                        raise("AttributeError", "właściwość '" + nameOf(name) + "' jest tylko do odczytu (brak set)");
                    if (p->setAccess) {
                        ClassObj* decl = as<FunctionObj>(p->setter)->owner;
                        ClassObj* from = currentClass();
                        if (from && from->genericBase) from = from->genericBase;
                        bool ok = decl && from && (from == decl || (p->setAccess == 1 && from->isSubclassOf(decl)));
                        if (!ok) raise("AttributeError", "set właściwości '" + nameOf(name) + "' jest " +
                                                         (p->setAccess == 2 ? "prywatne (private)" : "chronione (protected)"));
                    }
                    hard(callAccessorE(as<FunctionObj>(p->setter), obj, &v));
                    return;
                }
                if (setStatic(c, name, v)) return;
            }
        }
        Value val = v;
        for (auto& f : c->fields) {
            if (f.name != name) continue;
            if (!f.readonly && f.type && coerceFast(val, f.type)) break;
            if (f.readonly && !isCtorContext(c))
                raise("AttributeError", "pole '" + nameOf(name) + "' jest tylko do odczytu (readonly) — można je ustawić tylko w konstruktorze");
            if (f.type) val = coerce(v, f.type, classTypeEnv(c), nameOf(name).c_str());
            break;
        }
        if (!c->setAccess.empty() || c->anyAccess) {
            for (ClassObj* k : c->mro) {
                auto it = k->setAccess.find(name);
                if (it == k->setAccess.end()) continue;
                ClassObj* from = currentClass();
                if (from && from->genericBase) from = from->genericBase;
                bool ok = from && (from == k || (it->second == 1 && from->isSubclassOf(k)));
                if (!ok) raise("AttributeError", "set właściwości '" + nameOf(name) + "' jest " +
                                                 (it->second == 2 ? "prywatne (private)" : "chronione (protected)"));
                break;
            }
        }
        inst->setField(name, val);
        return;
    }
    if (isKind(obj, Kind::Class)) {
        auto* c = as<ClassObj>(obj);
        if (c->anyAccess) checkAccess(c, name, currentClass());
        if (setStatic(c, name, v)) return;
        c->attrs[name] = v;
        return;
    }
    if (isKind(obj, Kind::Module)) {
        auto* m = as<ModuleObj>(obj);
        if (m->env) { m->env->define(name, v); return; }
    }
    raise("AttributeError", "nie można ustawić atrybutu '" + nameOf(name) + "' obiektu typu '" + typeName(obj) + "'");
}

// ======================================================================= indeksowanie
static int64_t normIndex(Interp& I, const Value& key, int64_t n, const char* what) {
    int64_t i;
    if (key.isInt()) i = key.i;
    else if (key.isBool()) i = key.b;
    else I.raise("TypeError", std::string("indeks ") + what + " musi być liczbą całkowitą, nie '" + I.typeName(key) + "'");
    if (i < 0) i += n;
    if (i < 0 || i >= n) I.raise("IndexError", std::string("indeks ") + what + " poza zakresem");
    return i;
}

Value Interp::getItemE(const Value& obj, const Value& key) {
    if (obj.isObj()) {
        switch (obj.o->kind) {
            case Kind::Matrix: return matrixGetItem(*this, obj, key);
            case Kind::Bytes: {
                auto& d = as<BytesObj>(obj)->data;
                return Value::integer((unsigned char)d[normIndex(*this, key, (int64_t)d.size(), "bajtów")]);
            }
            case Kind::List: {
                auto& it = as<ListObj>(obj)->items;
                if (isKind(key, Kind::Tuple)) {  // siatka[i, j]
                    Value cur = obj;
                    for (auto& k : as<TupleObj>(key)->items) cur = getItem(cur, k);
                    return cur;
                }
                if (key.isInt() && (key.i >= (int64_t)it.size() || key.i < -(int64_t)it.size())) return fail("IndexError", "indeks listy poza zakresem");
                return it[normIndex(*this, key, (int64_t)it.size(), "listy")];
            }
            case Kind::Tuple: {
                auto& it = as<TupleObj>(obj)->items;
                return it[normIndex(*this, key, (int64_t)it.size(), "krotki")];
            }
            case Kind::Str: {
                auto& s = as<StrObj>(obj)->s;
                bool ascii = true;
                for (unsigned char c : s) if (c >= 0x80) { ascii = false; break; }
                if (ascii) return charStr((unsigned char)s[normIndex(*this, key, (int64_t)s.size(), "tekstu")]);
                auto cps = utf8Decode(s);
                int64_t i = normIndex(*this, key, (int64_t)cps.size(), "tekstu");
                return mkStr(utf8Encode(cps, i, i + 1));
            }
            case Kind::Dict: {
                Value* v = as<DictObj>(obj)->find(key);
                if (!v) return fail("KeyError", repr(key));
                return *v;
            }
            case Kind::Range: {
                auto* r = as<RangeObj>(obj);
                int64_t i = normIndex(*this, key, r->length(), "zakresu");
                return Value::integer(r->start + i * r->step);
            }
            case Kind::Group: {
                auto& it = as<GroupObj>(obj)->items;
                return it[normIndex(*this, key, (int64_t)it.size(), "grupy")];
            }
            case Kind::Query: case Kind::Thunk: {
                auto items = toVector(obj);
                return items[normIndex(*this, key, (int64_t)items.size(), "zapytania")];
            }
            case Kind::Instance: {
                static int gi = N("__getitem__");
                if (findInstanceMethod(as<InstanceObj>(obj), gi)) { Args a; a.pos.push_back(key); return callMethodE(obj, gi, a); }
                if (Value* b = backing(obj)) return getItemE(*b, key);
                break;
            }
            case Kind::Class: {
                // typy generyczne w wyrażeniach: list[int] — zwracamy typ bazowy
                return obj;
            }
            default: break;
        }
    }
    return fail("TypeError", "obiekt typu '" + typeName(obj) + "' nie obsługuje indeksowania");
}

Value Interp::getSlice(const Value& obj, const Value& lo, const Value& hi, const Value& stepV) {
    if (isKind(obj, Kind::Matrix)) {
        auto sl = makeObj<SliceObj>();
        sl->lo = lo; sl->hi = hi; sl->step = stepV;
        return matrixGetItem(*this, obj, Value::obj(sl));
    }
    if (isTensor(obj)) {
        auto sl = makeObj<SliceObj>();
        sl->lo = lo; sl->hi = hi; sl->step = stepV;
        return getItem(obj, Value::obj(sl));
    }
    int64_t step = stepV.isNone() ? 1 : stepV.isInt() ? stepV.i : (raise("TypeError", "krok wycinka musi być liczbą całkowitą"), 1);
    if (step == 0) raise("ValueError", "krok wycinka nie może być zerem");
    auto bounds = [&](int64_t n, int64_t& a, int64_t& b) {
        auto conv = [&](const Value& v, int64_t def) -> int64_t {
            if (v.isNone()) return def;
            if (!v.isInt()) raise("TypeError", "granice wycinka muszą być liczbami całkowitymi");
            int64_t x = v.i;
            if (x < 0) x += n;
            if (step > 0) return std::clamp<int64_t>(x, 0, n);
            return std::clamp<int64_t>(x, -1, n - 1);
        };
        a = conv(lo, step > 0 ? 0 : n - 1);
        b = conv(hi, step > 0 ? n : -1);
    };
    auto pick = [&](auto& src, auto make) {
        int64_t n = (int64_t)src.size(), a, b;
        bounds(n, a, b);
        decltype(src.begin()) dummy{};
        (void)dummy;
        std::vector<typename std::decay_t<decltype(src)>::value_type> out;
        if (step > 0) for (int64_t i = a; i < b; i += step) out.push_back(src[i]);
        else for (int64_t i = a; i > b; i += step) out.push_back(src[i]);
        return make(out);
    };
    if (isKind(obj, Kind::List)) return pick(as<ListObj>(obj)->items, [](auto& v) { return mkList(v); });
    if (isKind(obj, Kind::Tuple)) return pick(as<TupleObj>(obj)->items, [](auto& v) { return mkTuple(v); });
    if (isKind(obj, Kind::Bytes)) {
        std::vector<char> d(as<BytesObj>(obj)->data.begin(), as<BytesObj>(obj)->data.end());
        return pick(d, [](auto& v) { return mkBytes(std::string(v.begin(), v.end())); });
    }
    if (isKind(obj, Kind::Str)) {
        auto cps = utf8Decode(as<StrObj>(obj)->s);
        return pick(cps, [](auto& v) { return mkStr(utf8Encode(v)); });
    }
    if (isKind(obj, Kind::Range)) {
        auto* r = as<RangeObj>(obj);
        std::vector<Value> all;
        for (int64_t i = 0, n = r->length(); i < n; i++) all.push_back(Value::integer(r->start + i * r->step));
        return pick(all, [](auto& v) { return mkList(v); });
    }
    if (isKind(obj, Kind::Query) || isKind(obj, Kind::Group)) {
        auto all = toVector(obj);
        return pick(all, [](auto& v) { return mkList(v); });
    }
    raise("TypeError", "obiekt typu '" + typeName(obj) + "' nie obsługuje wycinków");
}

void Interp::setItem(const Value& obj, const Value& key, const Value& v) {
    if (isKind(obj, Kind::Matrix)) { matrixSetItem(*this, obj, key, v); return; }
    if (isKind(obj, Kind::List)) {
        if (isKind(key, Kind::Tuple)) {
            auto& ks = as<TupleObj>(key)->items;
            Value cur = obj;
            for (size_t i = 0; i + 1 < ks.size(); i++) cur = getItem(cur, ks[i]);
            setItem(cur, ks.back(), v);
            return;
        }
        auto* lo = as<ListObj>(obj);
        auto& it = lo->items;
        it[normIndex(*this, key, (int64_t)it.size(), "listy")] = checkElem(lo->elem, v, "element List");
        return;
    }
    if (isKind(obj, Kind::Dict)) {
        auto* d = as<DictObj>(obj);
        if (!d->keyT && !d->valT) { d->set(key, v); return; }
        checkElem(d->keyT, key, "klucz Dict");
        hashValue(key);
        d->set(key, checkElem(d->valT, v, "wartość Dict"));
        return;
    }
    if (isKind(obj, Kind::Instance)) {
        static int si = N("__setitem__");
        if (findInstanceMethod(as<InstanceObj>(obj), si)) { Args a; a.pos = {key, v}; callMethod(obj, si, a); return; }
        if (Value* b = backing(obj)) { setItem(*b, key, v); return; }
    }
    raise("TypeError", "obiekt typu '" + typeName(obj) + "' nie obsługuje przypisania do elementu");
}

void Interp::delItem(const Value& obj, const Value& key) {
    if (isKind(obj, Kind::List)) {
        auto& it = as<ListObj>(obj)->items;
        it.erase(it.begin() + normIndex(*this, key, (int64_t)it.size(), "listy"));
        return;
    }
    if (isKind(obj, Kind::Dict)) {
        if (!as<DictObj>(obj)->erase(key)) raise("KeyError", repr(key));
        return;
    }
    raise("TypeError", "obiekt nie obsługuje usuwania elementów");
}

// ======================================================================= operatory
static bool addOv(int64_t a, int64_t b, int64_t& r) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return true;
    r = a + b; return false;
}
static bool subOv(int64_t a, int64_t b, int64_t& r) {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return true;
    r = a - b; return false;
}
static bool mulOv(int64_t a, int64_t b, int64_t& r) {
    if (a == 0 || b == 0) { r = 0; return false; }
    if ((a == -1 && b == INT64_MIN) || (b == -1 && a == INT64_MIN)) return true;
    int64_t x = a * (uint64_t)b;
    if (x / b != a) return true;
    r = x; return false;
}

static const char* dunder(int op, bool reflected) {
    switch (op) {
        case OP_ADD: return reflected ? "__radd__" : "__add__";
        case OP_SUB: return reflected ? "__rsub__" : "__sub__";
        case OP_MUL: return reflected ? "__rmul__" : "__mul__";
        case OP_DIV: return reflected ? "__rtruediv__" : "__truediv__";
        case OP_FLOORDIV: return reflected ? "__rfloordiv__" : "__floordiv__";
        case OP_MOD: return reflected ? "__rmod__" : "__mod__";
        case OP_POW: return reflected ? "__rpow__" : "__pow__";
        case OP_MATMUL: return reflected ? "__rmatmul__" : "__matmul__";
        case OP_BAND: return reflected ? "__rand__" : "__and__";
        case OP_BOR: return reflected ? "__ror__" : "__or__";
        case OP_BXOR: return reflected ? "__rxor__" : "__xor__";
        case OP_SHL: return reflected ? "__rlshift__" : "__lshift__";
        case OP_SHR: return reflected ? "__rrshift__" : "__rshift__";
    }
    return nullptr;
}

Value Interp::binopE(int op, const Value& a, const Value& b, bool inplace) {
    if ((isKind(a, Kind::BigInt) || isKind(b, Kind::BigInt)) && op != OP_IN && op != OP_NOTIN && op != OP_IS && op != OP_ISNOT) {
        Value r;
        if (bigBinop(*this, op, a, b, r)) return r;
    }
    if ((isKind(a, Kind::Matrix) || isKind(b, Kind::Matrix)) && op != OP_IN && op != OP_NOTIN && op != OP_IS && op != OP_ISNOT) {
        Value r;
        if (matrixBinop(*this, op, a, b, r)) return r;   // także porównania: maska logiczna
    }
    if ((isTensor(a) || isTensor(b)) && op != OP_IN && op != OP_NOTIN && op != OP_IS && op != OP_ISNOT) return tensorBinop(*this, op, a, b);
    // porównania
    switch (op) {
        case OP_EQ: return Value::boolean(equals(a, b));
        case OP_NE: return Value::boolean(!equals(a, b));
        case OP_LT: return Value::boolean(compare(a, b) < 0);
        case OP_LE: return Value::boolean(compare(a, b) <= 0);
        case OP_GT: return Value::boolean(compare(a, b) > 0);
        case OP_GE: return Value::boolean(compare(a, b) >= 0);
        case OP_IN: return Value::boolean(contains(b, a));
        case OP_NOTIN: return Value::boolean(!contains(b, a));
        case OP_IS: return Value::boolean(identical(a, b));
        case OP_ISNOT: return Value::boolean(!identical(a, b));
    }
    if (isComplex(a) || isComplex(b)) {
        Value r;
        if (complexBinop(*this, op, a, b, r)) return r;
    }
    if (isKind(a, Kind::Matrix) || isKind(b, Kind::Matrix)) {
        Value r;
        if (matrixBinop(*this, op, a, b, r)) return r;
    }
    if (op == OP_EMUL || op == OP_EDIV || op == OP_EPOW) {   // na skalarach: zwykłe * / ^
        if (a.isNum() && b.isNum()) return binop(op == OP_EMUL ? OP_MUL : op == OP_EDIV ? OP_DIV : OP_POW, a, b, inplace);
        raise("TypeError", std::string("operator '") + opName(op) + "' wymaga liczb lub macierzy, otrzymano '" + typeName(a) + "' i '" + typeName(b) + "'");
    }
    if (isKind(a, Kind::Bytes)) {
        const std::string& x = as<BytesObj>(a)->data;
        if (op == OP_ADD && isKind(b, Kind::Bytes)) return mkBytes(x + as<BytesObj>(b)->data);
        if (op == OP_MUL && b.isInt()) { std::string r; for (int64_t i = 0; i < b.i; i++) r += x; return mkBytes(r); }
    }
    // liczby
    if (a.isNum() && b.isNum()) {
        bool isF = a.isFloat() || b.isFloat();
        if (!isF) {
            int64_t x = a.isInt() ? a.i : a.b, y = b.isInt() ? b.i : b.b, r = 0;
            switch (op) {
                case OP_ADD: if (addOv(x, y, r)) { Value o; bigBinop(*this, op, a, b, o); return o; } return Value::integer(r);
                case OP_SUB: if (subOv(x, y, r)) { Value o; bigBinop(*this, op, a, b, o); return o; } return Value::integer(r);
                case OP_MUL: if (mulOv(x, y, r)) { Value o; bigBinop(*this, op, a, b, o); return o; } return Value::integer(r);
                case OP_DIV: if (y == 0) return fail("ZeroDivisionError", "dzielenie przez zero"); return Value::flt((double)x / (double)y);
                case OP_FLOORDIV: {
                    if (y == 0) return fail("ZeroDivisionError", "dzielenie całkowite przez zero");
                    int64_t q = x / y;
                    if ((x % y != 0) && ((x < 0) != (y < 0))) q--;
                    return Value::integer(q);
                }
                case OP_MOD: {
                    if (y == 0) return fail("ZeroDivisionError", "modulo przez zero");
                    int64_t m = x % y;
                    if (m != 0 && ((m < 0) != (y < 0))) m += y;
                    return Value::integer(m);
                }
                case OP_POW: {
                    if (y < 0) return Value::flt(std::pow((double)x, (double)y));
                    int64_t res = 1, base = x, e = y;
                    while (e > 0) {
                        if (e & 1) { if (mulOv(res, base, res)) { Value o; bigBinop(*this, op, a, b, o); return o; } }
                        e >>= 1;
                        if (e > 0 && mulOv(base, base, base)) { Value o; bigBinop(*this, op, a, b, o); return o; }
                    }
                    return Value::integer(res);
                }
                case OP_BAND: return Value::integer(x & y);
                case OP_BOR: return Value::integer(x | y);
                case OP_BXOR: return Value::integer(x ^ y);
                case OP_SHL: {
                    if (y < 0) raise("ValueError", "ujemne przesunięcie");
                    if (x == 0) return Value::integer(0);
                    if (y < 63 && (x >= 0 ? x <= (INT64_MAX >> y) : x >= (INT64_MIN >> y))) return Value::integer((int64_t)((uint64_t)x << y));
                    Value o; bigBinop(*this, op, a, b, o); return o;   // dowolna precyzja
                }
                case OP_SHR: if (y < 0) raise("ValueError", "ujemne przesunięcie"); return Value::integer(y >= 64 ? (x < 0 ? -1 : 0) : x >> y);
            }
            if (a.isBool() && b.isBool()) {
                if (op == OP_BAND) return Value::boolean(a.b && b.b);
                if (op == OP_BOR) return Value::boolean(a.b || b.b);
            }
        } else {
            double x = a.num(), y = b.num();
            switch (op) {
                case OP_ADD: return Value::flt(x + y);
                case OP_SUB: return Value::flt(x - y);
                case OP_MUL: return Value::flt(x * y);
                case OP_DIV: if (y == 0) return fail("ZeroDivisionError", "dzielenie przez zero"); return Value::flt(x / y);
                case OP_FLOORDIV: if (y == 0) return fail("ZeroDivisionError", "dzielenie całkowite przez zero"); return Value::flt(std::floor(x / y));
                case OP_MOD: {
                    if (y == 0) return fail("ZeroDivisionError", "modulo przez zero");
                    double m = std::fmod(x, y);
                    if (m != 0 && ((m < 0) != (y < 0))) m += y;
                    return Value::flt(m);
                }
                case OP_POW: return Value::flt(std::pow(x, y));
                default: break;
            }
        }
    }
    if (a.isObj()) {
        Kind ka = a.o->kind;
        if (ka == Kind::Str && isKind(b, Kind::Str) && op == OP_ADD) return mkStr(as<StrObj>(a)->s + as<StrObj>(b)->s);
        if (ka == Kind::Str && b.isInt() && op == OP_MUL) {
            std::string r; for (int64_t i = 0; i < b.i; i++) r += as<StrObj>(a)->s; return mkStr(r);
        }
        if (ka == Kind::List && op == OP_ADD && isKind(b, Kind::List)) {
            if (inplace) {
                auto* la = as<ListObj>(a);
                auto y = as<ListObj>(b)->items;
                for (auto& z : y) z = checkElem(la->elem, z, "element List");
                la->items.insert(la->items.end(), y.begin(), y.end());
                return a;
            }
            std::vector<Value> r; auto &x = as<ListObj>(a)->items, &y = as<ListObj>(b)->items; r.reserve(x.size() + y.size()); r.insert(r.end(), x.begin(), x.end()); r.insert(r.end(), y.begin(), y.end()); return mkList(std::move(r));
        }
        if (ka == Kind::List && op == OP_ADD && inplace) {
            auto items = toVector(b);
            auto* la = as<ListObj>(a);
            for (auto& z : items) z = checkElem(la->elem, z, "element List");
            la->items.insert(la->items.end(), items.begin(), items.end()); return a;
        }
        if (ka == Kind::List && op == OP_MUL && b.isInt()) {
            std::vector<Value> r; auto& x = as<ListObj>(a)->items;
            if (b.i > 0 && x.size() < 1000000 && b.i < 100000000) r.reserve(x.size() * (size_t)b.i);
            for (int64_t i = 0; i < b.i; i++) r.insert(r.end(), x.begin(), x.end());
            return mkList(std::move(r));
        }
        if (ka == Kind::Tuple && op == OP_ADD && isKind(b, Kind::Tuple)) {
            std::vector<Value> r; auto &x = as<TupleObj>(a)->items, &y = as<TupleObj>(b)->items; r.reserve(x.size() + y.size()); r.insert(r.end(), x.begin(), x.end()); r.insert(r.end(), y.begin(), y.end()); return mkTuple(std::move(r));
        }
        if (ka == Kind::Tuple && op == OP_MUL && b.isInt()) {
            std::vector<Value> r; auto& x = as<TupleObj>(a)->items;
            if (b.i > 0 && x.size() < 1000000 && b.i < 100000000) r.reserve(x.size() * (size_t)b.i);
            for (int64_t i = 0; i < b.i; i++) r.insert(r.end(), x.begin(), x.end());
            return mkTuple(std::move(r));
        }
        if (ka == Kind::Set && isKind(b, Kind::Set) && (op == OP_BOR || op == OP_BAND || op == OP_SUB || op == OP_BXOR)) {
            auto* x = &as<SetObj>(a)->d; auto* y = &as<SetObj>(b)->d;
            auto r = makeObj<SetObj>();
            if (op == OP_BOR) { x->each([&](const Value& k, const Value&) { r->d.set(k, Value()); }); y->each([&](const Value& k, const Value&) { r->d.set(k, Value()); }); }
            if (op == OP_BAND) x->each([&](const Value& k, const Value&) { if (y->find(k)) r->d.set(k, Value()); });
            if (op == OP_SUB) x->each([&](const Value& k, const Value&) { if (!y->find(k)) r->d.set(k, Value()); });
            if (op == OP_BXOR) {
                x->each([&](const Value& k, const Value&) { if (!y->find(k)) r->d.set(k, Value()); });
                y->each([&](const Value& k, const Value&) { if (!x->find(k)) r->d.set(k, Value()); });
            }
            return Value::obj(r);
        }
        if (ka == Kind::Dict && isKind(b, Kind::Dict) && op == OP_BOR) {
            auto r = makeObj<DictObj>();
            as<DictObj>(a)->each([&](const Value& k, const Value& v) { r->set(k, v); });
            as<DictObj>(b)->each([&](const Value& k, const Value& v) { r->set(k, v); });
            return Value::obj(r);
        }
    }
    // przeciążanie operatorów
    const char* dn = dunder(op, false);
    if (dn) {
        if (isKind(a, Kind::Instance)) {
            if (inplace) {
                std::string ip = std::string("__i") + (dn + 2);
                int ipn = intern(ip);
                if (findInstanceMethod(as<InstanceObj>(a), ipn)) { Args x; x.pos.push_back(b); return callMethodE(a, ipn, x); }
            }
            int n = intern(dn);
            if (findInstanceMethod(as<InstanceObj>(a), n)) {
                Args x; x.pos.push_back(b);
                Value r = callMethodE(a, n, x);
                if (r.isErr()) return r;
                if (!(isKind(r, Kind::Instance) && as<InstanceObj>(r)->cls->name == "NotImplementedType")) return r;
            }
        }
        if (isKind(b, Kind::Instance)) {
            int n = intern(dunder(op, true));
            if (findInstanceMethod(as<InstanceObj>(b), n)) { Args x; x.pos.push_back(a); return callMethodE(b, n, x); }
        }
    }
    {   // class X(list): operator na opakowanej wartości
        Value* ba = backing(a);
        Value* bb = backing(b);
        if (ba || bb) {
            Value r = binop(op, ba ? *ba : a, bb ? *bb : b, false);
            if (inplace && ba && isKind(r, (*ba).o->kind)) { *ba = r; return a; }
            return r;
        }
    }
    if (op == OP_MOD && isKind(a, Kind::Str)) return strPercent(*this, a, b);   // "%d szt." % n
    return fail("TypeError", std::string("nieobsługiwane typy dla operatora '") + opName(op) + "': '" + typeName(a) + "' i '" + typeName(b) + "'");
}

Value Interp::unop(int op, const Value& a) {
    if (a.isInt() || a.isBool()) {
        int64_t x = a.isInt() ? a.i : a.b;
        if (op == OP_NEG) { if (x == INT64_MIN) return bigNeg(a); return Value::integer(-x); }
        if (op == OP_POS) return Value::integer(x);
        if (op == OP_INV) return Value::integer(~x);
    }
    if (a.isFloat()) {
        if (op == OP_NEG) return Value::flt(-a.f);
        if (op == OP_POS) return a;
    }
    if (isComplex(a)) return complexUnop(*this, op, a);
    if (isKind(a, Kind::BigInt)) {
        if (op == OP_NEG) return bigNeg(a);
        if (op == OP_POS) return a;
        Value r;
        bigBinop(*this, OP_SUB, bigNeg(a), Value::integer(1), r);   // ~x == -x - 1
        return r;
    }
    if (isKind(a, Kind::Matrix)) return matrixUnop(*this, op, a);
    if (isTensor(a)) return tensorUnop(*this, op, a);
    if (isKind(a, Kind::Instance)) {
        const char* n = op == OP_NEG ? "__neg__" : op == OP_POS ? "__pos__" : "__invert__";
        int id = intern(n);
        if (findInstanceMethod(as<InstanceObj>(a), id)) { Args x; return callMethod(a, id, x); }
    }
    raise("TypeError", std::string("nieobsługiwany typ dla jednoargumentowego '") + opName(op) + "': '" + typeName(a) + "'");
}

// ======================================================================= iteracja
void Interp::iterate(const Value& v, const std::function<bool(const Value&)>& f) {
    if (!v.isObj()) raise("TypeError", "obiekt typu '" + typeName(v) + "' nie jest iterowalny");
    switch (v.o->kind) {
        case Kind::List: {
            auto* l = as<ListObj>(v);
            for (size_t i = 0; i < l->items.size(); i++) { Value x = l->items[i]; if (!f(x)) return; }
            return;
        }
        case Kind::Tuple: { auto items = as<TupleObj>(v)->items; for (auto& x : items) if (!f(x)) return; return; }
        case Kind::Bytes: {
            std::string d = as<BytesObj>(v)->data;
            for (unsigned char c : d) if (!f(Value::integer(c))) return;
            return;
        }
        case Kind::Matrix: {
            for (auto& x : matrixIterate(v)) if (!f(x)) return;
            return;
        }
        case Kind::Generator: {
            Value keep = v;   // generator żyje przez całą pętlę
            auto* g = as<GeneratorObj>(v);
            Value x;
            while (genNext(g, Value(), x)) if (!f(x)) return;
            return;
        }
        case Kind::Str: {
            for (uint32_t cp : utf8Decode(as<StrObj>(v)->s)) { if (cp < 128) { if (!f(charStr((unsigned char)cp))) return; continue; } std::string s; utf8Append(s, cp); if (!f(mkStr(s))) return; }
            return;
        }
        case Kind::Dict: {
            std::vector<Value> keys;
            as<DictObj>(v)->each([&](const Value& k, const Value&) { keys.push_back(k); });
            for (auto& k : keys) if (!f(k)) return;
            return;
        }
        case Kind::Set: {
            std::vector<Value> keys;
            as<SetObj>(v)->d.each([&](const Value& k, const Value&) { keys.push_back(k); });
            for (auto& k : keys) if (!f(k)) return;
            return;
        }
        case Kind::Range: {
            auto* r = as<RangeObj>(v);
            int64_t n = r->length();
            for (int64_t i = 0; i < n; i++) if (!f(Value::integer(r->start + i * r->step))) return;
            return;
        }
        case Kind::Query: case Kind::Thunk: {
            auto items = toVector(v);
            for (auto& x : items) if (!f(x)) return;
            return;
        }
        case Kind::Group: { auto items = as<GroupObj>(v)->items; for (auto& x : items) if (!f(x)) return; return; }
        case Kind::Class: {
            auto* c = as<ClassObj>(v);
            if (c->flavor == ClassFlavor::Enum) { auto m = c->enumMembers; for (auto& x : m) if (!f(x)) return; return; }
            break;
        }
        case Kind::File: {
            auto* fo = as<FileObj>(v);
            if (!fo->fp) raise("ValueError", "operacja na zamkniętym pliku");
            std::string line;
            int c;
            while ((c = std::fgetc(fo->fp)) != EOF) {
                line += (char)c;
                if (c == '\n') { if (!f(mkStr(line))) return; line.clear(); }
            }
            if (!line.empty()) f(mkStr(line));
            return;
        }
        case Kind::Instance: {
            static int it = N("__iter__"), nx = N("__next__");
            auto* inst = as<InstanceObj>(v);
            if (!findInstanceMethod(inst, it)) if (Value* b = backing(v)) { Value bb = *b; iterate(bb, f); return; }
            if (findInstanceMethod(inst, it)) {
                Args a;
                Value r = callMethod(v, it, a);
                if (isKind(r, Kind::Instance) && findInstanceMethod(as<InstanceObj>(r), nx)) {
                    for (;;) {
                        Value x;
                        if (!iterNext(r, x) || !f(x)) return;
                    }
                }
                iterate(r, f);
                return;
            }
            if (findInstanceMethod(inst, nx)) {
                for (;;) {
                    Value x;
                    if (!iterNext(v, x) || !f(x)) return;
                }
            }
            break;
        }
        default: break;
    }
    raise("TypeError", "obiekt typu '" + typeName(v) + "' nie jest iterowalny");
}

bool Interp::iterNext(const Value& iterator, Value& out) {
    static const int nx = N("__next__");
    static ClassObj* stop = cls("StopIteration");
    try {
        ArgsLease a;
        out = callMethodE(iterator, nx, *a.a);
    } catch (AxThrow& e) {
        out = failWith(e.exc);
    }
    if (!out.isErr()) return true;
    if (!isInstance(pending, stop)) throwPending();
    pending = Value();
    return false;
}

std::vector<Value> Interp::toVector(const Value& v) {
    if (isKind(v, Kind::List)) return as<ListObj>(v)->items;
    if (isKind(v, Kind::Tuple)) return as<TupleObj>(v)->items;
    if (isKind(v, Kind::Query)) return materialize(as<QueryObj>(v));
    if (isKind(v, Kind::Thunk)) return runThunk(as<ThunkObj>(v));
    if (isKind(v, Kind::Group)) return as<GroupObj>(v)->items;
    std::vector<Value> out;
    iterate(v, [&](const Value& x) { out.push_back(x); return true; });
    return out;
}

int64_t Interp::length(const Value& v) {
    if (v.isObj()) {
        switch (v.o->kind) {
            case Kind::Str: return (int64_t)utf8Length(as<StrObj>(v)->s);
            case Kind::Bytes: return (int64_t)as<BytesObj>(v)->data.size();
            case Kind::Matrix: return matrixLength(v);
            case Kind::List: return (int64_t)as<ListObj>(v)->items.size();
            case Kind::Tuple: return (int64_t)as<TupleObj>(v)->items.size();
            case Kind::Dict: return (int64_t)as<DictObj>(v)->count;
            case Kind::Set: return (int64_t)as<SetObj>(v)->d.count;
            case Kind::Range: return as<RangeObj>(v)->length();
            case Kind::Group: return (int64_t)as<GroupObj>(v)->items.size();
            case Kind::Query: case Kind::Thunk: return (int64_t)toVector(v).size();
            case Kind::Class: if (as<ClassObj>(v)->flavor == ClassFlavor::Enum) return (int64_t)as<ClassObj>(v)->enumMembers.size(); break;
            case Kind::Instance: {
                static int ln = N("__len__");
                if (findInstanceMethod(as<InstanceObj>(v), ln)) {
                    Args a; Value r = callMethod(v, ln, a);
                    if (!r.isInt()) raise("TypeError", "__len__ musi zwracać int");
                    return r.i;
                }
                if (Value* b = backing(v)) return length(*b);
                break;
            }
            default: break;
        }
    }
    raise("TypeError", "obiekt typu '" + typeName(v) + "' nie ma długości");
}

// ======================================================================= typy (sprawdzanie w czasie wykonania)
static bool intRange(const std::string& n, int64_t& lo, int64_t& hi, bool& isUnsigned64) {
    isUnsigned64 = false;
    if (n == "i8") { lo = -128; hi = 127; return true; }
    if (n == "i16") { lo = -32768; hi = 32767; return true; }
    if (n == "i32") { lo = INT32_MIN; hi = INT32_MAX; return true; }
    if (n == "i64" || n == "isize" || n == "int" || n == "i128") { lo = INT64_MIN; hi = INT64_MAX; return true; }
    if (n == "u8") { lo = 0; hi = 255; return true; }
    if (n == "u16") { lo = 0; hi = 65535; return true; }
    if (n == "u32") { lo = 0; hi = UINT32_MAX; return true; }
    if (n == "u64" || n == "usize" || n == "u128") { lo = 0; hi = INT64_MAX; isUnsigned64 = true; return true; }
    return false;
}

bool Interp::checkType(const Value& v, TypeNode* t, const EnvRef& env, Value* conv) {
    if (!t) return true;
    if (t->optional && v.isNone()) return true;
    if (t->code == TC_UNKNOWN) typeCodeOf(t);
    if (t->code == TC_NAMED) {
        for (Env* e = env.get(); e; e = e->parent.get()) {
            Var* var = e->find(t->id);
            if (!var) continue;
            if (isKind(var->v, Kind::Class)) return isInstance(v, as<ClassObj>(var->v));
            if (!isKind(var->v, Kind::TypeAlias)) return true;
            auto* al = as<TypeAliasObj>(var->v);
            Value c = v;
            if (coerceFast(c, al->type)) { if (conv) *conv = c; return true; }
            Value keep = var->v;      // alias żyje przez całe sprawdzanie
            return checkType(v, al->type, al->env ? al->env : env, conv);
        }
        return true;   // parametr generyczny (T) lub typ nieznany
    }
    if (!t->alts.empty()) {
        for (TypeNode* a : t->alts) if (checkType(v, a, env, conv)) return true;
        return false;
    }
    const std::string& n = t->name;
    int64_t lo, hi; bool u64;
    if (isKind(v, Kind::BigInt)) {
        if (n == "int") return true;
        if (n == "f64" || n == "float" || n == "f32") { if (conv) *conv = Value::flt(bigToDouble(v)); return true; }
        if (intRange(n, lo, hi, u64)) raise("OverflowError", "wartość " + bigToString(v) + " poza zakresem typu " + n);
    }
    if (intRange(n, lo, hi, u64)) {
        if (v.isBool()) return false;
        if (!v.isInt()) return false;
        if (v.i < lo || v.i > hi) raise("OverflowError", "wartość " + std::to_string(v.i) + " poza zakresem typu " + n);
        return true;
    }
    if (n == "f16" || n == "bf16" || n == "f32" || n == "f64" || n == "float") {
        if (v.isFloat()) {
            if (n == "f32" || n == "f16" || n == "bf16") { if (conv) *conv = Value::flt((double)(float)v.f); }
            return true;
        }
        if (v.isInt()) { if (conv) *conv = Value::flt((double)v.i); return true; }
        return false;
    }
    if (n == "complex" || n == "complex64" || n == "complex128" || n == "c64" || n == "c128") {
        if (isComplex(v)) return true;
        if (v.isNum() && !v.isBool()) { if (conv) *conv = mkComplex(v.num(), 0); return true; }
        return false;
    }
    if (n == "bool") return v.isBool();
    if (n == "str" || n == "char") return isKind(v, Kind::Str);
    if (n == "none") return v.isNone();
    if (n == "dyn" || n == "any" || n == "Any" || n == "object" || n == "?" || n == "never") return true;
    // kolekcje: list / List<T>, dict / Dict<K, V>, set / Set<T>, tuple<A, B>
    auto argOk = [&](const TagRef& tag, TypeNode* want) {
        std::string need = canonType(want, env);
        return need == "any" || tag->canon == "any" || tag->canon == need;
    };
    if (n == "list" || n == "List") {
        if (!isKind(v, Kind::List)) return false;
        if (t->args.empty()) return true;
        auto* l = as<ListObj>(v);
        if (l->elem && l->elem->canon != "any") return argOk(l->elem, t->args[0]);   // List<T> jest niezmiennicza jak w C#
        TypeNode* et = t->args[0];
        const bool ints = et->name == "int" && !et->optional && et->args.empty() && et->alts.empty();
        for (auto& x : l->items) if (!(ints && x.isInt()) && !checkType(x, et, env, nullptr)) return false;
        // xs: List<int> = [1, 2] — lista dynamiczna staje się listą typowaną
        if (conv && n == "List" && canonType(t->args[0], env) != "any")
            l->elem = makeTag(Value::obj(makeObj<TypeAliasObj>("", t->args[0], env)));
        return true;
    }
    if (n == "set" || n == "Set") {
        if (!isKind(v, Kind::Set)) return false;
        if (t->args.empty()) return true;
        auto* st = as<SetObj>(v);
        if (st->elem && st->elem->canon != "any") return argOk(st->elem, t->args[0]);
        bool ok = true;
        st->d.each([&](const Value& k, const Value&) { if (ok && !checkType(k, t->args[0], env, nullptr)) ok = false; });
        if (ok && conv && n == "Set" && canonType(t->args[0], env) != "any")
            st->elem = makeTag(Value::obj(makeObj<TypeAliasObj>("", t->args[0], env)));
        return ok;
    }
    if (n == "dict" || n == "Dict") {
        if (!isKind(v, Kind::Dict)) return false;
        if (t->args.size() != 2) return true;
        auto* d = as<DictObj>(v);
        if (d->keyT && (d->keyT->canon != "any" || d->valT->canon != "any"))
            return argOk(d->keyT, t->args[0]) && argOk(d->valT, t->args[1]);
        bool ok = true;
        d->each([&](const Value& k, const Value& x) {
            if (ok && (!checkType(k, t->args[0], env, nullptr) || !checkType(x, t->args[1], env, nullptr))) ok = false;
        });
        if (ok && conv && n == "Dict" && (canonType(t->args[0], env) != "any" || canonType(t->args[1], env) != "any")) {
            d->keyT = makeTag(Value::obj(makeObj<TypeAliasObj>("", t->args[0], env)));
            d->valT = makeTag(Value::obj(makeObj<TypeAliasObj>("", t->args[1], env)));
        }
        return ok;
    }
    if (n == "tuple" || n == "Tuple") {
        if (!isKind(v, Kind::Tuple)) return false;
        auto& items = as<TupleObj>(v)->items;
        if (t->args.empty()) return true;
        if (t->args.size() == 1) { for (auto& x : items) if (!checkType(x, t->args[0], env, nullptr)) return false; return true; }
        if (t->args.size() != items.size()) return false;
        for (size_t i = 0; i < items.size(); i++) if (!checkType(items[i], t->args[i], env, nullptr)) return false;
        return true;
    }
    if (n == "range") return isKind(v, Kind::Range);
    if (n == "fn") return isCallable(v);
    if (n == "Task") return isKind(v, Kind::Task);
    if (n == "Query" || n == "Iterable" || n == "Queryable") return true;
    if (n == "bytes") return isKind(v, Kind::Bytes);
    if (n == "tensor") return tensorCheck(*this, v, t, env, conv);
    if (n == "buffer" || n == "vec" || n == "ptr" || n == "cstr" || n == "Mutex" ||
        n == "Atomic" || n == "Channel")
        return true;
    if (!n.empty() && std::isdigit((unsigned char)n[0])) return true;
    // typy użytkownika
    int id = intern(n.substr(n.rfind('.') == std::string::npos ? 0 : n.rfind('.') + 1));
    Value tv;
    bool found = false;
    for (Env* e = env.get(); e; e = e->parent.get()) if (Var* var = e->find(id)) { tv = var->v; found = true; break; }
    if (!found) return true;   // parametr generyczny (T) lub typ nieznany w etapie 1
    if (isKind(tv, Kind::Class)) {
        ClassObj* c = as<ClassObj>(tv);
        if (!isInstance(v, c)) return false;
        if (t->args.empty() || c->typeParams.empty() || !isKind(v, Kind::Instance)) return true;
        // Box<int>: argumenty typu obiektu muszą się zgadzać (niezmienniczość jak w C#)
        const TypeBindings& have = classBindings(as<InstanceObj>(v)->cls);
        for (size_t i = 0; i < c->typeParams.size() && i < t->args.size(); i++) {
            std::string need = canonType(t->args[i], env);
            if (need == "any") continue;
            for (auto& b : have) {
                if (b.first != c->typeParams[i]) continue;
                std::string got = bindingCanon(b.second);
                if (got != "any" && got != need) return false;
            }
        }
        return true;
    }
    if (isKind(tv, Kind::TypeAlias)) {
        auto* al = as<TypeAliasObj>(tv);
        return checkType(v, al->type, al->env ? al->env : env, conv);
    }
    return true;
}

static std::string typeStr(TypeNode* t) {
    if (!t) return "?";
    if (!t->alts.empty()) {
        std::string s;
        for (size_t i = 0; i < t->alts.size(); i++) { if (i) s += " | "; s += typeStr(t->alts[i]); }
        return s;
    }
    std::string s = t->name;
    if (!t->args.empty()) {
        s += "<";
        for (size_t i = 0; i < t->args.size(); i++) { if (i) s += ", "; s += typeStr(t->args[i]); }
        s += ">";
    }
    if (t->optional) s += "?";
    return s;
}

Value Interp::coerce(const Value& v, TypeNode* t, const EnvRef& env, const char* what) {
    Value conv = v;
    if (checkType(v, t, env, &conv)) return conv;
    std::string want = typeStr(t);
    if (t->alts.empty() && t->args.empty()) {          // parametr typu: T -> "int (T)"
        int id = intern(t->name);
        for (Env* e = env.get(); e; e = e->parent.get()) {
            if (Var* var = e->find(id)) {
                if (isKind(var->v, Kind::TypeAlias)) {
                    std::string resolved = canonType(t, env, 0, true);
                    if (resolved != want && resolved != "any") want = resolved + " (" + want + ")";
                }
                break;
            }
        }
    }
    raise("TypeError", std::string(what) + ": oczekiwano typu " + want + ", otrzymano " + typeName(v) + " (" + repr(v) + ")");
}

Value Interp::zeroValue(TypeNode* t) {
    if (!t) return Value();
    if (t->optional) return Value();
    const std::string& n = t->name;
    int64_t lo, hi; bool u;
    if (intRange(n, lo, hi, u)) return Value::integer(0);
    if (n == "f16" || n == "bf16" || n == "f32" || n == "f64" || n == "float") return Value::flt(0.0);
    if (n == "bool") return Value::boolean(false);
    if (n == "str") return mkStr("");
    if (n == "list") return mkList();
    if (n == "dict") return mkDict();
    if (n == "set") return Value::obj(makeObj<SetObj>());
    if (n == "tuple") return mkTuple();
    if (n == "tensor") return tensorZero(*this, t);
    return Value();
}

// ======================================================================= moduły
EnvRef Interp::makeModuleEnv(const std::string& file, ModuleObj* mod) {
    EnvRef env = newEnv(builtins, true);
    env->file = new std::string(file);   // żyje do końca programu
    env->module = mod;
    return env;
}

Value Interp::runModuleSource(const std::string& src, const std::string& file, const EnvRef& env) {
    Node* prog = loadProgram(src, file, replMode && file == "<repl>");
    CheckOptions opt;
    if (file == "<repl>" || file == "<exec>") {
        opt.topNeeds = callerNeeds();
        opt.outer = [&](int name) -> const FuncDecl* {
            for (Env* e = env.get(); e; e = e->parent.get())
                if (Var* v = e->find(name)) return isKind(v->v, Kind::Function) ? as<FunctionObj>(v->v)->decl : nullptr;
            return nullptr;
        };
    }
    enforceChecks(prog, file, opt);
    if (coverage) coverageCollect(*this, prog, file);
    const std::string* savedFile = curFile;
    int savedLine = curLine;
    curFile = env->file;
    std::vector<std::pair<Node*, EnvRef>> defers;
    deferStack.push_back(&defers);
    try {
        Sig r = hard(execStatements(prog, env));
        if (r == Sig::Return) raise("SyntaxError", "'return' poza funkcją");
        if (r == Sig::Break || r == Sig::Continue) raise("SyntaxError", "'break'/'continue' poza pętlą");
    } catch (...) {
        deferStack.pop_back();
        for (auto it = defers.rbegin(); it != defers.rend(); ++it) eval(it->first, it->second);
        curFile = savedFile; curLine = savedLine;
        throw;
    }
    deferStack.pop_back();
    for (auto it = defers.rbegin(); it != defers.rend(); ++it) eval(it->first, it->second);
    curFile = savedFile; curLine = savedLine;
    return Value();
}

static bool readFile(const std::string& path, std::string& out) {
    if (embeddedFile(path, out)) return true;
    std::FILE* f = openFileUtf8(path, "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF) out.erase(0, 3);
    return true;
}

static std::string dirOf(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? "." : p.substr(0, s);
}

void Interp::needsError(uint8_t needs, const std::string& what) {
    const std::string who = frames.empty() ? "" : frames.back().fn->decl->name;
    raise("NeedsError", "funkcja '" + who + "' używa '" + what + "', więc musi to deklarować — dopisz: needs " + needNames(needs & ~callerNeeds()));
}

// oznacza funkcje modułu natywnego zależnościami (nativeNeeds), sprawdzanymi przy odczycie atrybutu
static void tagNativeNeeds(const std::string& name, const Value& mod) {
    if (!isKind(mod, Kind::Module)) return;
    for (auto& n : as<ModuleObj>(mod)->natives) {
        if (isKind(n.second, Kind::Builtin)) as<BuiltinObj>(n.second)->needs = nativeNeeds(name, nameOf(n.first));
        else if (isKind(n.second, Kind::Module)) tagNativeNeeds(name + "." + nameOf(n.first), n.second);
    }
}

bool Interp::findModule(const std::string& dotted, int level, const std::string* fromFile, std::string& path, std::string& src) {
    std::string baseDir;
    if (level > 0) {
        baseDir = dirOf(fromFile ? *fromFile : scriptDir + "/x");
        for (int i = 1; i < level; i++) baseDir = dirOf(baseDir);
    }
    std::string rel = dotted;
    for (auto& ch : rel) if (ch == '.') ch = '/';
    // pakiet projektu (axiom.toml): import pakiet -> plik wejściowy, import pakiet.x -> src/x.ax pakietu
    if (level == 0 && !packages.empty()) {
        size_t dot = dotted.find('.');
        auto it = packages.find(dotted.substr(0, dot));
        if (it != packages.end()) {
            std::vector<std::string> files;
            if (dot == std::string::npos) files.push_back(it->second.first);
            else {
                std::string sub = rel.substr(dot + 1);
                for (const char* pat : {".ax", "/module.ax", ".axc", "/module.axc"}) files.push_back(it->second.second + "/" + sub + pat);
            }
            for (auto& f : files) if (!f.empty() && readFile(f, src)) { path = f; return true; }
            return false;
        }
    }
    std::vector<std::string> dirs;
    if (level > 0) dirs.push_back(baseDir);
    else {
        if (fromFile) dirs.push_back(dirOf(*fromFile));
        dirs.push_back(scriptDir);
        for (auto& p : searchPaths) dirs.push_back(p);
    }
    for (auto& d : dirs) {
        for (const char* pat : {".ax", "/module.ax", ".axc", "/module.axc"}) {
            path = d + "/" + rel + pat;
            if (rel.empty()) { if (pat[0] != '/') continue; path = d + pat; }
            if (readFile(path, src)) return true;
        }
    }
    return false;
}

Value Interp::importModule(const std::string& dotted, int level) {
    std::string baseDir;
    std::string key = dotted;
    if (level > 0) {
        baseDir = dirOf(curFile ? *curFile : scriptDir + "/x");
        for (int i = 1; i < level; i++) baseDir = dirOf(baseDir);
        key = baseDir + "|" + dotted;
    }
    auto cached = modules.find(key);
    if (cached != modules.end()) return cached->second;
    if (level == 0) {
        Value nat = nativeModule(dotted);
        if (nat.isNone()) nat = stdlib2Module(*this, dotted);
        if (!nat.isNone()) { extendNativeModule(*this, dotted, nat); tagNativeNeeds(dotted, nat); modules[key] = nat; return nat; }
    }
    std::string path, src;
    if (!findModule(dotted, level, curFile, path, src)) {
        if (level == 0 && packages.count(dotted.substr(0, dotted.find('.'))))
            raise("ImportError", "pakiet '" + dotted.substr(0, dotted.find('.')) + "' nie zawiera modułu '" + dotted + "' (sprawdź axiom.toml / axiom install)");
        raise("ImportError", "nie znaleziono modułu '" + std::string(level ? std::string(level, '.') : "") + dotted + "'");
    }
    auto mod = makeObj<ModuleObj>(dotted.empty() ? dirOf(path) : dotted);
    mod->env = makeModuleEnv(path, mod.get());
    Value mv = Value::obj(mod);
    modules[key] = mv;
    const size_t floor = needsFloor;
    needsFloor = frames.size();        // kod modułu nie należy do funkcji, która go importuje
    try {
        runModuleSource(src, path, mod->env);
    } catch (SyntaxError& se) {
        needsFloor = floor;
        modules.erase(key);
        raise("SyntaxError", se.kind.empty() ? se.file + ":" + std::to_string(se.line) + ":" + std::to_string(se.col) + ": " + se.what() : se.report());
    } catch (...) {
        needsFloor = floor;
        modules.erase(key);
        throw;
    }
    needsFloor = floor;
    return mv;
}

void Interp::execImport(Node* s, const EnvRef& env) {
    if (s->flag) {
        std::string spec = s->s;
        if (spec.rfind("py:", 0) == 0) raise("ImportError", "most do Pythona (import py \"...\") będzie dostępny w etapie 6");
        env->define(s->name, importCHeader(*this, spec.substr(2), nameOf(s->name)));
        return;
    }
    const std::string& dotted = s->s;
    Value mod = importModule(dotted, 0);
    if (s->name >= 0) { env->define(s->name, mod); return; }
    size_t dot = dotted.find('.');
    if (dot == std::string::npos) { env->define(intern(dotted), mod); return; }
    // import a.b.c — wiążemy 'a', a podmoduły jako atrybuty
    std::string first = dotted.substr(0, dot);
    Value top;
    try { top = importModule(first, 0); }
    catch (AxThrow&) {
        auto pkg = makeObj<ModuleObj>(first);
        pkg->env = newEnv(builtins, true);
        top = Value::obj(pkg);
        modules[first] = top;
    }
    Value cur = top;
    size_t start = dot + 1;
    std::string prefix = first;
    while (true) {
        size_t nd = dotted.find('.', start);
        std::string part = dotted.substr(start, nd == std::string::npos ? std::string::npos : nd - start);
        prefix += "." + part;
        Value sub = importModule(prefix, 0);
        if (isKind(cur, Kind::Module)) {
            auto* m = as<ModuleObj>(cur);
            if (m->env) m->env->define(intern(part), sub);
            else m->natives[intern(part)] = sub;
        }
        cur = sub;
        if (nd == std::string::npos) break;
        start = nd + 1;
    }
    env->define(intern(first), top);
}

void Interp::execImportFrom(Node* s, const EnvRef& env) {
    Value mod = importModule(s->s, (int)s->ival);
    if (s->flag) {
        auto* m = as<ModuleObj>(mod);
        for (auto& kv : m->natives) if (nameOf(kv.first)[0] != '_') env->define(kv.first, kv.second);
        if (m->env) for (auto& v : m->env->vars) if (nameOf(v.name)[0] != '_') env->define(v.name, v.v);
        return;
    }
    for (size_t i = 0; i + 1 < s->names.size(); i += 2) {
        int nm = s->names[i], alias = s->names[i + 1];
        Value v;
        if (!tryGetAttr(mod, nm, v)) {
            std::string sub = s->s.empty() ? nameOf(nm) : s->s + "." + nameOf(nm);
            try { v = importModule(sub, (int)s->ival); }
            catch (AxThrow&) { raise("ImportError", "nie można zaimportować '" + nameOf(nm) + "' z modułu '" + s->s + "'"); }
        }
        env->define(alias, v);
    }
}

int Interp::runFile(const std::string& path) {
    std::string src;
    if (!readFile(path, src)) {
        std::fprintf(stderr, "axiom: %s%s'\n", tr("nie można otworzyć pliku '").c_str(), path.c_str());
        return 2;
    }
    scriptDir = dirOf(path);
    auto mod = makeObj<ModuleObj>("__main__");
    mod->env = makeModuleEnv(path, mod.get());
    modules["__main__"] = Value::obj(mod);
    mod->env->define(N("__name__"), mkStr("__main__"));
    try {
        runModuleSource(src, path, mod->env);
        Var* mainVar = mod->env->find(N("main"));
        if (mainVar && isKind(mainVar->v, Kind::Function)) {
            auto* f = as<FunctionObj>(mainVar->v);
            Args a;
            if (!f->decl->params.empty()) {
                std::vector<Value> av;
                for (auto& s : argv) av.push_back(mkStr(s));
                a.pos.push_back(mkList(av));
            }
            curLine = f->decl->line;
            curFile = mod->env->file;
            Value r = callFunction(f, a, nullptr);
            r = schedAwait(*this, r);
            schedDrain(*this);
            std::fflush(stdout);
            if (r.isInt()) return (int)r.i;
        }
        schedDrain(*this);
    } catch (AxThrow& e) {
        std::fflush(stdout);
        std::string msg = formatException(e.exc);
        std::fprintf(stderr, "%s\n", msg.c_str());
        return 1;
    } catch (SyntaxError& se) {
        std::fflush(stdout);
        std::fprintf(stderr, "%s\n", se.report().c_str());
        return 1;
    }
    std::fflush(stdout);
    return 0;
}

// ======================================================================= axiom test
#ifdef _WIN32
#include <io.h>
static bool stdoutIsTerminal() { return _isatty(_fileno(stdout)) != 0; }
#else
#include <unistd.h>
static bool stdoutIsTerminal() { return isatty(1) != 0; }
#endif
static std::string xmlEscape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '&': o += "&amp;"; break;
            case '"': o += "&quot;"; break;
            default: o += c;
        }
    }
    return o;
}

// Uruchamia pliki w trybie testów: kod modułu wykonuje się normalnie (bez main()), a każdy blok
// test "nazwa" { ... } — osobno, po załadowaniu modułu. Wyjątek w teście = test niezaliczony.
int Interp::runTests(const std::vector<std::string>& files, const std::string& filter, const std::string& junitPath) {
    testMode = true;
    int ok = 0, failed = 0, errors = 0;
    struct Result { std::string file, name, error; double ms; bool pass; };
    std::vector<Result> results;
    for (auto& path : files) {
        std::string src;
        std::printf("== %s\n", path.c_str());
        if (!readFile(path, src)) {
            std::printf("  %s %s\n", L("BŁĄD", "FAIL"), (tr("nie można otworzyć pliku '") + path + "'").c_str());
            errors++;
            continue;
        }
        scriptDir = dirOf(path);
        pendingTests.clear();
        auto mod = makeObj<ModuleObj>("__test__");
        mod->env = makeModuleEnv(path, mod.get());
        mod->env->define(N("__name__"), mkStr("__test__"));
        try {
            runModuleSource(src, path, mod->env);
        } catch (AxThrow& e) {
            std::fflush(stdout);
            std::printf("  %s %s\n%s\n", L("BŁĄD", "FAIL"), L("ładowanie modułu", "loading module"), formatException(e.exc).c_str());
            results.push_back({path, "<module>", formatException(e.exc), 0, false});
            errors++;
            continue;
        } catch (SyntaxError& se) {
            std::string m = se.kind.empty() ? std::to_string(se.line) + ":" + std::to_string(se.col) + ": " + tr("błąd składni") + ": " + tr(se.what()) : se.report();
            std::printf("  %s %s\n", L("BŁĄD", "FAIL"), m.c_str());
            results.push_back({path, "<module>", m, 0, false});
            errors++;
            continue;
        }
        if (pendingTests.empty()) std::printf("  %s\n", L("(brak bloków test)", "(no test blocks)"));
        auto tests = pendingTests;
        pendingTests.clear();
        for (auto& t : tests) {
            const std::string& name = t.node->s;
            if (!filter.empty() && name.find(filter) == std::string::npos) continue;
            auto t0 = std::chrono::steady_clock::now();
            std::string err;
            curFile = t.file;
            try {
                if (t.node->fn) err = runProperty(t.node, t.env, name, path);
                else hard(execBlock(t.node->a, t.env, true));
            } catch (AxThrow& e) {
                err = formatException(e.exc);
            } catch (SyntaxError& se) {
                err = se.kind.empty() ? tr("błąd składni") + ": " + tr(se.what()) : se.report();
            }
            frames.clear();
            handling.clear();
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::fflush(stdout);
            if (err.empty()) {
                ok++;
                if (stdoutIsTerminal()) std::printf("  OK    %s (%.1f ms)\n", name.c_str(), ms);
                else std::printf("  OK    %s\n", name.c_str());
            } else {
                failed++;
                std::printf("  %s  %s\n", L("BŁĄD", "FAIL"), name.c_str());
                std::string ind;
                for (char c : err) { ind += c; if (c == '\n') ind += "        "; }
                std::printf("        %s\n", ind.c_str());
            }
            results.push_back({path, name, err, ms, err.empty()});
        }
    }
    std::printf("\n%s: %d %s, %d %s%s\n", L("Wynik", "Result"), ok, L("zaliczonych", "passed"), failed + errors,
                L("niezaliczonych", "failed"), errors ? (" (" + std::to_string(errors) + " " + L("błędów ładowania", "load errors") + ")").c_str() : "");
    std::fflush(stdout);
    if (!junitPath.empty()) {
        std::FILE* f = openFileUtf8(junitPath, "wb");
        if (f) {
            std::string x = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuites name=\"axiom\" tests=\"" +
                            std::to_string(results.size()) + "\" failures=\"" + std::to_string(failed + errors) + "\">\n";
            std::string curSuite;
            for (auto& r : results) {
                if (r.file != curSuite) {
                    if (!curSuite.empty()) x += "  </testsuite>\n";
                    curSuite = r.file;
                    x += "  <testsuite name=\"" + xmlEscape(r.file) + "\">\n";
                }
                char ms[32];
                std::snprintf(ms, sizeof ms, "%.4f", r.ms / 1000.0);
                x += "    <testcase classname=\"" + xmlEscape(r.file) + "\" name=\"" + xmlEscape(r.name) + "\" time=\"" + ms + "\"";
                if (r.pass) x += "/>\n";
                else x += ">\n      <failure message=\"" + xmlEscape(r.error.substr(r.error.rfind('\n') + 1)) + "\">" +
                          xmlEscape(r.error) + "</failure>\n    </testcase>\n";
            }
            if (!curSuite.empty()) x += "  </testsuite>\n";
            x += "</testsuites>\n";
            std::fwrite(x.data(), 1, x.size(), f);
            std::fclose(f);
        }
    }
    testMode = false;
    return failed + errors > 0 ? 1 : 0;
}

} // namespace ax
