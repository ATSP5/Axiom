// Axiom — obliczanie wyrażeń.
#include "fast.h"
#include <cmath>

namespace ax {

template <class F> static void compLoop(Interp& I, Node* comp, size_t idx, const EnvRef& env, const F& emit) {
    if (idx == comp->list.size()) { emit(env); return; }
    Node* cf = comp->list[idx];
    Value it = I.eval(cf->b, env);
    EnvRef e;
    auto body = [&](const Value& item) -> bool {
        if (!e || e->rc != 1) e = newEnv(env);      // zasięg przechwycony przez lambdę: następny obieg dostaje nowy
        if (cf->a->k == NK::Name) e->add(cf->a->name, item);
        else I.assignTarget(cf->a, item, e, true);
        bool ok = true;
        for (Node* cond : cf->list) if (!I.truthy(I.eval(cond, e))) { ok = false; break; }
        if (ok) compLoop(I, comp, idx + 1, e, emit);
        if (e->rc == 1) e->clearVars();
        return true;
    };
    if (isKind(it, Kind::Range)) {
        auto* r = as<RangeObj>(it);
        for (int64_t i = 0, n = r->length(); i < n; i++) body(Value::integer(r->start + i * r->step));
        return;
    }
    I.iterate(it, body);
}

// Stałe (liczby, teksty) mają gotową wartość zapisaną w węźle drzewa.
static const Value* makeConst(Node* e) {
    Value* v = new Value();
    switch (e->k) {
        case NK::Int: *v = Value::integer(e->ival); break;
        case NK::Float: *v = Value::flt(e->fval); break;
        case NK::Str: *v = mkStr(e->s); break;
        default: break;
    }
    e->cval = v;
    return v;
}

const Value* peekName(Interp& I, Node* e, Env* env) {
    const int name = e->name;
    static const int thisId = intern("this");
    for (Env* x = env; x; x = x->parent.get()) {
        if (Var* v = x->find(name, e->hint)) {
            if (x->classBody && !x->classBody->staticNames.empty()) return nullptr;
            return &v->v;
        }
        if (x->boundary && x->fn && x->fn->isMethod) {
            Var* tv = x->find(thisId);
            if (!tv || !isKind(tv->v, Kind::Instance)) continue;
            auto* inst = as<InstanceObj>(tv->v);
            if (inst->cls->builtinBase) return nullptr;
            if (Value* f = inst->field(name)) return inst->cls->anyAccess && !I.accessOk(inst->cls, name, x->ownerClass) ? nullptr : f;
            if (inst->cls->lookup(name)) return nullptr;
        }
    }
    return nullptr;
}

const Value* peekItem(Interp& I, Node* e, const EnvRef& env) {
    if (e->list.size() != 1) return nullptr;
    const Value* o = peek(I, e->a, env);
    if (!o || !o->isObj()) return nullptr;
    const std::vector<Value>* items;
    if (o->o->kind == Kind::List) items = &as<ListObj>(*o)->items;
    else if (o->o->kind == Kind::Tuple) items = &as<TupleObj>(*o)->items;
    else return nullptr;
    const Value* k = peek(I, e->list[0], env);
    if (!k || !k->isInt()) return nullptr;
    int64_t i = k->i < 0 ? k->i + (int64_t)items->size() : k->i;
    return i >= 0 && i < (int64_t)items->size() ? &(*items)[(size_t)i] : nullptr;
}

const Value* peekField(Interp& I, Node* e, const EnvRef& env) {
    const Value* o = peek(I, e->a, env);
    if (!o || !isKind(*o, Kind::Instance)) return nullptr;
    auto* inst = as<InstanceObj>(*o);
    if (inst->cls->anyAccess && !I.accessOk(inst->cls, e->name, I.currentClass())) return nullptr;
    return inst->field(e->name);
}

TypeCode typeCodeOf(TypeNode* t) {
    TypeCode c = TC_SLOW;
    if (t->alts.empty() && !t->optional && t->args.empty()) {
        const std::string& n = t->name;
        if (n == "int" || n == "i64" || n == "isize" || n == "i128") c = TC_INT;
        else if (n == "f64" || n == "float") c = TC_F64;
        else if (n == "bool") c = TC_BOOL;
        else if (n == "str" || n == "char") c = TC_STR;
        else if (n == "dyn" || n == "any" || n == "Any" || n == "object") c = TC_ANY;
        else {
            // nazwy, którym checkType nadaje znaczenie wbudowane
            static const std::unordered_set<std::string> special = {
                "i8", "i16", "i32", "u8", "u16", "u32", "u64", "usize", "u128", "f16", "bf16", "f32", "complex", "complex64",
                "complex128", "c64", "c128", "none", "?", "never", "list", "List", "set", "Set", "dict", "Dict", "tuple", "Tuple",
                "range", "fn", "Task", "Query", "Iterable", "Queryable", "bytes", "tensor", "buffer", "vec", "ptr", "cstr",
                "Mutex", "Atomic", "Channel"};
            if (!n.empty() && !special.count(n) && !(n[0] >= '0' && n[0] <= '9')) {
                t->id = intern(n.substr(n.rfind('.') == std::string::npos ? 0 : n.rfind('.') + 1));
                c = TC_NAMED;
            }
        }
    }
    t->code = c;
    return c;
}

bool computeSimple(FuncDecl* d) {
    bool ok = !d->noBody && !d->hasYield && !d->isAsync && d->typeParams.empty() && !d->isExtern && d->body;
    std::unordered_set<int> seen;
    for (auto& p : d->params)
        if (p.kind != ParamKind::Normal || p.kwOnly || !seen.insert(p.name).second) ok = false;
    d->simple = ok ? 1 : 0;
    return ok;
}

bool computePlainArgs(Node* call) {
    bool ok = true;
    for (Node* a : call->list) if (a->k != NK::ArgPos) ok = false;
    call->mark = ok ? 1 : 2;
    return ok;
}

static bool containsWalrus(Node* n) {
    if (!n) return false;
    if (n->k == NK::Walrus) return true;
    for (Node* c : {n->a, n->b, n->c, n->d}) if (containsWalrus(c)) return true;
    for (Node* c : n->list) if (containsWalrus(c)) return true;
    for (Node* c : n->list2) if (containsWalrus(c)) return true;
    return false;
}
ScopeMode computeScope(Node* blk) {
    ScopeMode m = SM_NONE;
    for (Node* s : blk->list) {
        switch (s->k) {
            case NK::ExprStmt: case NK::Return: case NK::Break: case NK::Continue: case NK::Pass: case NK::Raise:
            case NK::If: case NK::While: case NK::For: break;
            case NK::Assign:
                if (s->list.size() != 1) { m = SM_ALWAYS; break; }
                if (s->list[0]->k == NK::Name) { if (m == SM_NONE) m = SM_CHECK; }
                else if (s->list[0]->k != NK::Attr && s->list[0]->k != NK::Index) m = SM_ALWAYS;
                break;
            case NK::AugAssign:
                if (s->a->k == NK::Name) { if (m == SM_NONE) m = SM_CHECK; }
                else if (s->a->k != NK::Attr && s->a->k != NK::Index) m = SM_ALWAYS;
                break;
            default: m = SM_ALWAYS; break;      // deklaracje, importy, with, try, match...
        }
    }
    if (m != SM_ALWAYS && containsWalrus(blk)) m = SM_ALWAYS;
    blk->scope = m;
    return m;
}

static bool containsDefer(Node* n) {
    if (!n) return false;
    if (n->k == NK::Defer) return true;
    for (Node* c : {n->a, n->b, n->c, n->d}) if (containsDefer(c)) return true;
    for (Node* c : n->list) if (containsDefer(c)) return true;
    for (Node* c : n->list2) if (containsDefer(c)) return true;
    return false;
}
bool computeHasDefer(Node* blk) {
    bool d = containsDefer(blk);
    blk->mark = d ? 2 : 1;
    return d;
}

AX_NOINLINE static void warnXor(Interp& I) {
    I.warn("'^' to w Axiom potęga, nie XOR (literał szesnastkowy / binarny sugeruje operację bitową) — XOR: 'a xor b'");
}

// Małe osobne funkcje zamiast jednej dużej: krótsze ramki stosu przy głęboko zagnieżdżonych wyrażeniach.
// Wartość podwyrażenia; błąd od razu wraca do wywołującego.
#define EV(var, node) Value var = evalE(node, env); if (var.isErr()) return var

AX_NOINLINE Value Interp::evalBinary(Node* e, const EnvRef& env) {
    Value ta, tb, r;
    const Value* a = peek(*this, e->a, env);
    if (!a) { ta = evalE(e->a, env); if (ta.isErr()) return ta; a = &ta; }
    const Value* b = peek(*this, e->b, env);
    if (!b) {
        if (a != &ta) { ta = *a; a = &ta; }      // obliczenie b może zmienić zmienną
        tb = evalE(e->b, env); if (tb.isErr()) return tb;
        b = &tb;
    }
    if (!e->flag2 && arithFast(e->op, *a, *b, r)) return r;
    curLine = e->line;
    if (a != &ta) ta = *a;
    if (b != &tb) tb = *b;
    if (e->flag2 && ta.isInt() && tb.isInt()) warnXor(*this);
    return binopE(e->op, ta, tb);
}

AX_NOINLINE Value Interp::evalCompare(Node* e, const EnvRef& env) {
    if (e->names.size() != 1) return evalSlow(e, env);
    // pojedyncze porównanie: wynik binop (dla macierzy: maska logiczna)
    Value ta, tb, r;
    const Value* a = peek(*this, e->list[0], env);
    if (!a) { ta = evalE(e->list[0], env); if (ta.isErr()) return ta; a = &ta; }
    const Value* b = peek(*this, e->list[1], env);
    if (!b) {
        if (a != &ta) { ta = *a; a = &ta; }
        tb = evalE(e->list[1], env); if (tb.isErr()) return tb;
        b = &tb;
    }
    if (arithFast(e->names[0], *a, *b, r)) return r;
    curLine = e->line;
    if (a != &ta) ta = *a;
    if (b != &tb) tb = *b;
    r = binopE(e->names[0], ta, tb);
    if (r.isErr()) return r;
    return r.isBool() || isKind(r, Kind::Matrix) || isTensor(r) ? r : Value::boolean(truthy(r));
}

AX_NOINLINE Value Interp::evalAttr(Node* e, const EnvRef& env) {
    if (const Value* v = peekField(*this, e, env)) return *v;
    Value t;
    const Value* o = peek(*this, e->a, env);
    if (!o) { t = evalE(e->a, env); if (t.isErr()) return t; o = &t; }
    if (isKind(*o, Kind::Instance)) {
        auto* inst = as<InstanceObj>(*o);
        if (!inst->cls->anyAccess) {
            if (Value* f = inst->field(e->name)) return *f;
            const Value* m = inst->cls->lookup(e->name);
            if (m && isKind(*m, Kind::Property)) {
                curLine = e->line;
                return propertyGetE(*m, *o);
            }
        }
    }
    if (e->flag && o->isNone()) return Value();
    if (o != &t) t = *o;
    curLine = e->line;
    return getAttrE(t, e->name);
}

AX_NOINLINE Value Interp::evalIndex(Node* e, const EnvRef& env) {
    if (const Value* v = peekItem(*this, e, env)) return *v;
    if (e->list.size() != 1 || e->list[0]->k == NK::Slice) return evalSlow(e, env);
    Value to, tk;
    const Value* o = peek(*this, e->a, env);
    if (!o) { to = evalE(e->a, env); if (to.isErr()) return to; o = &to; }
    const Value* k = peek(*this, e->list[0], env);
    if (!k) {
        if (o != &to) { to = *o; o = &to; }
        tk = evalE(e->list[0], env); if (tk.isErr()) return tk;
        k = &tk;
    }
    if (k->isInt() && o->isObj()) {
        const std::vector<Value>* items = o->o->kind == Kind::List ? &as<ListObj>(*o)->items
                                        : o->o->kind == Kind::Tuple ? &as<TupleObj>(*o)->items : nullptr;
        if (items) {
            int64_t i = k->i < 0 ? k->i + (int64_t)items->size() : k->i;
            if (i >= 0 && i < (int64_t)items->size()) return (*items)[(size_t)i];
        }
    }
    if (o != &to) to = *o;
    if (k != &tk) tk = *k;
    curLine = e->line;
    return getItemE(to, tk);
}

AX_NOINLINE Value Interp::evalLogic(Node* e, const EnvRef& env) {
    if (e->k == NK::Not) { Value v = evalE(e->a, env); return v.isErr() ? v : Value::boolean(!truthy(v)); }
    if (e->k == NK::Unary) {
        Value v = evalE(e->a, env); if (v.isErr()) return v;
        if (e->op == OP_NEG) {
            if (v.isFloat()) return Value::flt(-v.f);
            if (v.isInt() && v.i != INT64_MIN) return Value::integer(-v.i);
        }
        curLine = e->line;
        return unop(e->op, v);
    }
    Value a = evalE(e->a, env); if (a.isErr()) return a;
    if (truthy(a) == (e->k == NK::Or)) return a;
    return evalE(e->b, env);
}

Value Interp::evalE(Node* e, const EnvRef& env) {
    switch (e->k) {
        case NK::Int: case NK::Float: case NK::Str:
            if (e->cval) return *static_cast<const Value*>(e->cval);
            if (e->k == NK::Str ? !e->flag : e->s.empty()) return *makeConst(e);
            return evalSlow(e, env);
        case NK::None: return Value();
        case NK::True: return Value::boolean(true);
        case NK::False: return Value::boolean(false);
        case NK::Name:
            if (const Value* v = peek(*this, e, env)) return *v;
            return lookup(e->name, env, e);
        case NK::Binary: return evalBinary(e, env);
        case NK::Compare: return evalCompare(e, env);
        case NK::Attr: return evalAttr(e, env);
        case NK::Index: return evalIndex(e, env);
        case NK::Call: return evalCall(e, env);
        case NK::And: case NK::Or: case NK::Not: case NK::Unary: return evalLogic(e, env);
        default: return evalSlow(e, env);
    }
}

AX_NOINLINE Value Interp::evalSlow(Node* e, const EnvRef& env) {
    switch (e->k) {
        case NK::Int:
            if (e->s.size() > 4 && e->s.compare(0, 4, "big:") == 0) return parseBigInt(e->s.substr(4), e->op ? e->op : 10);
            if (!e->s.empty()) {
                if (!e->type) { e->type = new TypeNode(); e->type->name = e->s; }
                return coerce(Value::integer(e->ival), e->type, env, "literał");
            }
            return Value::integer(e->ival);
        case NK::Float:
            if (e->s == "i") return mkComplex(0.0, e->fval);
            if (e->s == "f32" || e->s == "f16" || e->s == "bf16") return Value::flt((double)(float)e->fval);
            return Value::flt(e->fval);
        case NK::Str: return e->flag ? mkBytes(e->s) : mkStr(e->s);
        case NK::MatLit: {   // mat[1, 2; 3, 4]
            std::vector<std::vector<Value>> rows;
            size_t k = 0;
            for (int n : e->names) {
                std::vector<Value> row;
                for (int i = 0; i < n; i++) row.push_back(eval(e->list[k++], env));
                rows.push_back(row);
            }
            curLine = e->line;
            return matrixLiteral(*this, rows);
        }
        case NK::Ellipsis: return Value();
        case NK::GenericInst: return specialize(eval(e->a, env), e->type->args, env);   // Box<int>, List<str>, f<T>
        case NK::FStr: {
            std::string out;
            for (Node* part : e->list) {
                if (part->k == NK::Str) { out += part->s; continue; }
                Value v = evalE(part->a, env); if (v.isErr()) return v;
                if (part->op == 'r' || part->op == 'a') out += format(mkStr(repr(v)), part->s);
                else if (part->op == 's') out += format(mkStr(str(v)), part->s);
                else out += format(v, part->s);
            }
            return mkStr(out);
        }
        case NK::Tuple: {
            auto t = makeObj<TupleObj>();
            for (Node* x : e->list) {
                if (x->k == NK::Starred) { auto v = toVector(eval(x->a, env)); t->items.insert(t->items.end(), v.begin(), v.end()); }
                else { EV(v, x); t->items.push_back(std::move(v)); }
            }
            if (!e->names.empty() && e->names.size() == t->items.size()) t->names = e->names;
            return Value::obj(t);
        }
        case NK::List: {
            auto l = makeObj<ListObj>();
            l->items.reserve(e->list.size());
            for (Node* x : e->list) {
                if (x->k == NK::Starred) { auto v = toVector(eval(x->a, env)); l->items.insert(l->items.end(), v.begin(), v.end()); }
                else { EV(v, x); l->items.push_back(std::move(v)); }
            }
            return Value::obj(l);
        }
        case NK::Dict: {
            auto d = makeObj<DictObj>();
            for (size_t i = 0; i < e->list.size(); i++) {
                if (!e->list[i]) {
                    Value src = evalE(e->list2[i], env); if (src.isErr()) return src;
                    if (!isKind(src, Kind::Dict)) raise("TypeError", "'**' w słowniku wymaga słownika");
                    as<DictObj>(src)->each([&](const Value& k, const Value& v) { d->set(k, v); });
                    continue;
                }
                Value k = evalE(e->list[i], env); if (k.isErr()) return k;
                hashValue(k);
                EV(v, e->list2[i]);
                d->set(k, v);
            }
            return Value::obj(d);
        }
        case NK::Set: {
            auto s = makeObj<SetObj>();
            for (Node* x : e->list) {
                if (x->k == NK::Starred) { for (auto& v : toVector(eval(x->a, env))) { hashValue(v); s->d.set(v, Value()); } }
                else { Value v = evalE(x, env); if (v.isErr()) return v; hashValue(v); s->d.set(v, Value()); }
            }
            return Value::obj(s);
        }
        case NK::ListComp: case NK::GenComp: {
            auto l = makeObj<ListObj>();
            compLoop(*this, e, 0, env, [&](const EnvRef& ce) { l->items.push_back(eval(e->a, ce)); });
            return Value::obj(l);
        }
        case NK::SetComp: {
            auto s = makeObj<SetObj>();
            compLoop(*this, e, 0, env, [&](const EnvRef& ce) { Value v = eval(e->a, ce); hashValue(v); s->d.set(v, Value()); });
            return Value::obj(s);
        }
        case NK::DictComp: {
            auto d = makeObj<DictObj>();
            compLoop(*this, e, 0, env, [&](const EnvRef& ce) { Value k = eval(e->a, ce); hashValue(k); d->set(k, eval(e->b, ce)); });
            return Value::obj(d);
        }
        case NK::Index: {
            Value obj = evalE(e->a, env); if (obj.isErr()) return obj;
            if (e->list.size() == 1) {      // wycinek (zwykły indeks obsługuje eval)
                Node* k = e->list[0];
                Value lo = k->a ? eval(k->a, env) : Value();
                Value hi = k->b ? eval(k->b, env) : Value();
                Value st = k->c ? eval(k->c, env) : Value();
                curLine = e->line;
                return getSlice(obj, lo, hi, st);
            }
            std::vector<Value> keys;
            for (Node* k : e->list) {
                if (k->k == NK::Slice) {   // A[0:2, :] — wycinek jako wartość (macierze)
                    auto sl = makeObj<SliceObj>();
                    if (k->a) sl->lo = eval(k->a, env);
                    if (k->b) sl->hi = eval(k->b, env);
                    if (k->c) sl->step = eval(k->c, env);
                    keys.push_back(Value::obj(sl));
                    continue;
                }
                keys.push_back(eval(k, env));
            }
            curLine = e->line;
            return getItemE(obj, mkTuple(keys));
        }
        case NK::Compare: {               // łańcuch a < b < c
            Value left = evalE(e->list[0], env); if (left.isErr()) return left;
            for (size_t i = 0; i < e->names.size(); i++) {
                Value right = evalE(e->list[i + 1], env); if (right.isErr()) return right;
                curLine = e->line;
                if (!truthy(binop(e->names[i], left, right))) return Value::boolean(false);
                left = right;
            }
            return Value::boolean(true);
        }
        case NK::Coalesce: { Value a = evalE(e->a, env); if (a.isErr()) return a; return a.isNone() ? evalE(e->b, env) : a; }
        case NK::Ternary: { EV(c, e->b); return evalE(truthy(c) ? e->a : e->c, env); }
        case NK::Lambda: return Value::obj(makeObj<FunctionObj>(e->fn, env));
        case NK::IfExpr: {
            for (size_t i = 0; i < e->list.size(); i++) { EV(c, e->list[i]); if (truthy(c)) return blockValueE(e->list2[i], env); }
            return blockValueE(e->c, env);
        }
        case NK::MatchExpr: {
            Sig sg = Sig::None;
            Value v = execMatchE(e, env, true, &sg);
            if (v.isErr()) return v;
            if (sg != Sig::None) throw ControlSignal{sg};
            return v;
        }
        case NK::DoBlock: return blockValueE(e->a, env);
        case NK::Range: {
            EV(a, e->a);
            EV(b, e->b);
            Value st = e->c ? evalE(e->c, env) : Value::integer(1);
            if (st.isErr()) return st;
            if ((a.isFloat() || b.isFloat() || st.isFloat()) && a.isNum() && b.isNum() && st.isNum()) {
                // zakres zmiennoprzecinkowy (jak dwukropek w MATLAB: 0:0.25:1) — liczba elementów liczona
                // z tolerancją błędu zaokrągleń, elementy jako start + k * krok (bez kumulacji błędu)
                double lo = a.num(), hi = b.num(), s = st.num();
                if (s == 0) raise("ValueError", "krok zakresu nie może być zerem");
                if (!std::isfinite(lo) || !std::isfinite(hi) || !std::isfinite(s))
                    raise("ValueError", "granice i krok zakresu muszą być skończone");
                double q = (hi - lo) / s;
                double tol = 3 * 2.220446049250313e-16 * std::max(std::fabs(lo), std::fabs(hi)) / std::fabs(s) + 1e-10;
                std::vector<Value> items;
                if (q >= -tol) {
                    double n = std::floor(q + tol);
                    if (n > 1e8) raise("MemoryError", "zakres ma zbyt wiele elementów");
                    int64_t cnt = (int64_t)n;
                    items.reserve((size_t)cnt + 1);
                    for (int64_t k = 0; k <= cnt; k++) {
                        double x = lo + (double)k * s;
                        if (k == cnt && std::fabs(x - hi) <= tol * std::fabs(s)) x = hi;   // dokładny koniec
                        items.push_back(Value::flt(x));
                    }
                }
                return mkList(std::move(items));
            }
            auto toI = [&](const Value& v) -> int64_t {
                if (v.isInt()) return v.i;
                if (v.isBool()) return v.b;
                raise("TypeError", "granice zakresu muszą być liczbami całkowitymi, nie '" + typeName(v) + "'");
            };
            int64_t lo = toI(a), hi = toI(b), step = toI(st);
            if (step == 0) raise("ValueError", "krok zakresu nie może być zerem");
            if (e->flag) hi += step > 0 ? 1 : -1;
            return Value::obj(makeObj<RangeObj>(lo, hi, step));
        }
        case NK::Await: {
            Value v = evalE(e->a, env); if (v.isErr()) return v;
            return schedAwait(*this, v);
        }
        case NK::Spawn: {
            Node* body = e->a;
            EnvRef senv = env;
            std::string nm = body->k == NK::Call && body->a && body->a->k == NK::Name ? nameOf(body->a->name) : std::string();
            return schedSpawn(*this, [this, body, senv]() { return eval(body, senv); }, nm);
        }
        case NK::Walrus: {
            Value v = evalE(e->a, env); if (v.isErr()) return v;
            assignName(e->name, v, env);
            return v;
        }
        case NK::Yield: {
            if (genStack.empty()) raise("SyntaxError", "'yield' poza generatorem");
            GeneratorObj* g = genStack.back();
            auto emit = [&](const Value& v) {
                g->current = v;
                coYield(g->co.get());   // wraca przy następnym next() / send()
                Value s = g->sent;
                g->sent = Value();
                return s;
            };
            if (e->flag) {   // yield from
                Value src = evalE(e->a, env); if (src.isErr()) return src;
                iterate(src, [&](const Value& x) { emit(x); return true; });
                return Value();
            }
            if (!e->a) return emit(Value());
            EV(yv, e->a);
            return emit(yv);
        }
        case NK::Query: return evalQueryExpr(e, env);
        case NK::Move: {               // zmienna oddaje wartość; dalsze użycie wyklucza kontrola własności
            for (Env* x = env.get(); x; x = x->parent.get())
                if (Var* v = x->find(e->a->name)) {
                    Value out = std::move(v->v);
                    v->v = Value();
                    return out;
                }
            return evalE(e->a, env);
        }
        case NK::Starred: raise("SyntaxError", "wyrażenie '*' w niedozwolonym miejscu");
        default:
            curLine = e->line;
            raise("SyntaxError", "nieobsługiwane wyrażenie");
    }
}

} // namespace ax
