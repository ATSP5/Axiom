// Axiom — obliczanie wyrażeń.
#include "interp.h"
#include <cmath>

namespace ax {

static void compLoop(Interp& I, Node* comp, size_t idx, const EnvRef& env, const std::function<void(const EnvRef&)>& emit) {
    if (idx == comp->list.size()) { emit(env); return; }
    Node* cf = comp->list[idx];
    Value it = I.eval(cf->b, env);
    I.iterate(it, [&](const Value& item) -> bool {
        EnvRef e = newEnv(env);
        I.assignTarget(cf->a, item, e, true);
        for (Node* cond : cf->list) if (!I.truthy(I.eval(cond, e))) return true;
        compLoop(I, comp, idx + 1, e, emit);
        return true;
    });
}

Value Interp::eval(Node* e, const EnvRef& env) {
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
        case NK::None: case NK::Ellipsis: return Value();
        case NK::True: return Value::boolean(true);
        case NK::False: return Value::boolean(false);
        case NK::Name: return lookup(e->name, env, e);
        case NK::GenericInst: return specialize(eval(e->a, env), e->type->args, env);   // Box<int>, List<str>, f<T>
        case NK::FStr: {
            std::string out;
            for (Node* part : e->list) {
                if (part->k == NK::Str) { out += part->s; continue; }
                Value v = eval(part->a, env);
                if (part->op == 'r' || part->op == 'a') out += format(mkStr(repr(v)), part->s);
                else if (part->op == 's') out += format(mkStr(str(v)), part->s);
                else out += format(v, part->s);
            }
            return mkStr(out);
        }
        case NK::Tuple: {
            auto t = std::make_shared<TupleObj>();
            for (Node* x : e->list) {
                if (x->k == NK::Starred) { auto v = toVector(eval(x->a, env)); t->items.insert(t->items.end(), v.begin(), v.end()); }
                else t->items.push_back(eval(x, env));
            }
            if (!e->names.empty() && e->names.size() == t->items.size()) t->names = e->names;
            return Value::obj(t);
        }
        case NK::List: {
            auto l = std::make_shared<ListObj>();
            l->items.reserve(e->list.size());
            for (Node* x : e->list) {
                if (x->k == NK::Starred) { auto v = toVector(eval(x->a, env)); l->items.insert(l->items.end(), v.begin(), v.end()); }
                else l->items.push_back(eval(x, env));
            }
            return Value::obj(l);
        }
        case NK::Dict: {
            auto d = std::make_shared<DictObj>();
            for (size_t i = 0; i < e->list.size(); i++) {
                if (!e->list[i]) {
                    Value src = eval(e->list2[i], env);
                    if (!isKind(src, Kind::Dict)) raise("TypeError", "'**' w słowniku wymaga słownika");
                    as<DictObj>(src)->each([&](const Value& k, const Value& v) { d->set(k, v); });
                    continue;
                }
                Value k = eval(e->list[i], env);
                hashValue(k);
                d->set(k, eval(e->list2[i], env));
            }
            return Value::obj(d);
        }
        case NK::Set: {
            auto s = std::make_shared<SetObj>();
            for (Node* x : e->list) {
                if (x->k == NK::Starred) { for (auto& v : toVector(eval(x->a, env))) { hashValue(v); s->d.set(v, Value()); } }
                else { Value v = eval(x, env); hashValue(v); s->d.set(v, Value()); }
            }
            return Value::obj(s);
        }
        case NK::ListComp: case NK::GenComp: {
            auto l = std::make_shared<ListObj>();
            compLoop(*this, e, 0, env, [&](const EnvRef& ce) { l->items.push_back(eval(e->a, ce)); });
            return Value::obj(l);
        }
        case NK::SetComp: {
            auto s = std::make_shared<SetObj>();
            compLoop(*this, e, 0, env, [&](const EnvRef& ce) { Value v = eval(e->a, ce); hashValue(v); s->d.set(v, Value()); });
            return Value::obj(s);
        }
        case NK::DictComp: {
            auto d = std::make_shared<DictObj>();
            compLoop(*this, e, 0, env, [&](const EnvRef& ce) { Value k = eval(e->a, ce); hashValue(k); d->set(k, eval(e->b, ce)); });
            return Value::obj(d);
        }
        case NK::Attr: {
            Value obj = eval(e->a, env);
            if (e->flag && obj.isNone()) return Value();
            curLine = e->line;
            return getAttr(obj, e->name);
        }
        case NK::Index: {
            Value obj = eval(e->a, env);
            if (e->list.size() == 1) {
                Node* k = e->list[0];
                if (k->k == NK::Slice) {
                    Value lo = k->a ? eval(k->a, env) : Value();
                    Value hi = k->b ? eval(k->b, env) : Value();
                    Value st = k->c ? eval(k->c, env) : Value();
                    curLine = e->line;
                    return getSlice(obj, lo, hi, st);
                }
                Value key = eval(k, env);
                curLine = e->line;
                return getItem(obj, key);
            }
            std::vector<Value> keys;
            for (Node* k : e->list) {
                if (k->k == NK::Slice) {   // A[0:2, :] — wycinek jako wartość (macierze)
                    auto sl = std::make_shared<SliceObj>();
                    if (k->a) sl->lo = eval(k->a, env);
                    if (k->b) sl->hi = eval(k->b, env);
                    if (k->c) sl->step = eval(k->c, env);
                    keys.push_back(Value::obj(sl));
                    continue;
                }
                keys.push_back(eval(k, env));
            }
            curLine = e->line;
            return getItem(obj, mkTuple(keys));
        }
        case NK::Call: return evalCall(e, env);
        case NK::Unary: {
            Value v = eval(e->a, env);
            curLine = e->line;
            return unop(e->op, v);
        }
        case NK::Binary: {
            Value a = eval(e->a, env);
            Value b = eval(e->b, env);
            curLine = e->line;
            if (e->flag2 && a.isInt() && b.isInt())
                warn("'^' to w Axiom potęga, nie XOR (literał szesnastkowy / binarny sugeruje operację bitową) — XOR: 'a xor b'");
            return binop(e->op, a, b);
        }
        case NK::Compare: {
            Value left = eval(e->list[0], env);
            if (e->names.size() == 1) {   // pojedyncze porównanie: wynik binop (dla macierzy: maska logiczna)
                Value right = eval(e->list[1], env);
                curLine = e->line;
                Value r = binop(e->names[0], left, right);
                return r.isBool() || isKind(r, Kind::Matrix) ? r : Value::boolean(truthy(r));
            }
            for (size_t i = 0; i < e->names.size(); i++) {
                Value right = eval(e->list[i + 1], env);
                curLine = e->line;
                if (!truthy(binop(e->names[i], left, right))) return Value::boolean(false);
                left = right;
            }
            return Value::boolean(true);
        }
        case NK::And: { Value a = eval(e->a, env); return truthy(a) ? eval(e->b, env) : a; }
        case NK::Or: { Value a = eval(e->a, env); return truthy(a) ? a : eval(e->b, env); }
        case NK::Not: return Value::boolean(!truthy(eval(e->a, env)));
        case NK::Coalesce: { Value a = eval(e->a, env); return a.isNone() ? eval(e->b, env) : a; }
        case NK::Ternary: return truthy(eval(e->b, env)) ? eval(e->a, env) : eval(e->c, env);
        case NK::Lambda: return Value::obj(std::make_shared<FunctionObj>(e->fn, env));
        case NK::IfExpr: {
            for (size_t i = 0; i < e->list.size(); i++) if (truthy(eval(e->list[i], env))) return blockValue(e->list2[i], env);
            return blockValue(e->c, env);
        }
        case NK::MatchExpr: {
            Sig sg = Sig::None;
            Value v = execMatch(e, env, true, &sg);
            if (sg != Sig::None) throw ControlSignal{sg};
            return v;
        }
        case NK::DoBlock: return blockValue(e->a, env);
        case NK::Range: {
            Value a = eval(e->a, env), b = eval(e->b, env);
            Value st = e->c ? eval(e->c, env) : Value::integer(1);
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
            return Value::obj(std::make_shared<RangeObj>(lo, hi, step));
        }
        case NK::Await: {
            Value v = eval(e->a, env);
            return schedAwait(*this, v);
        }
        case NK::Spawn: {
            Node* body = e->a;
            EnvRef senv = env;
            std::string nm = body->k == NK::Call && body->a && body->a->k == NK::Name ? nameOf(body->a->name) : std::string();
            return schedSpawn(*this, [this, body, senv]() { return eval(body, senv); }, nm);
        }
        case NK::Walrus: {
            Value v = eval(e->a, env);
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
                Value src = eval(e->a, env);
                iterate(src, [&](const Value& x) { emit(x); return true; });
                return Value();
            }
            return emit(e->a ? eval(e->a, env) : Value());
        }
        case NK::Query: return evalQueryExpr(e, env);
        case NK::Starred: raise("SyntaxError", "wyrażenie '*' w niedozwolonym miejscu");
        default:
            curLine = e->line;
            raise("SyntaxError", "nieobsługiwane wyrażenie");
    }
}

} // namespace ax
