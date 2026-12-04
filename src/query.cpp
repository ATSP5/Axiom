// Axiom — zapytania (LINQ): wyrażenia from...select oraz metody .where().select()...
//
// Etap 1: zapytania są leniwe (obliczane przy iteracji / materializacji) i wykonywane
// sekwencyjnie. Tryb `parallel` / `.par()` zachowuje semantykę (w tym reguły kolejności),
// a prawdziwe wykonanie wielowątkowe pojawi się w etapie 4 (Parallel Runtime).
#include "interp.h"
#include <algorithm>
#include <numeric>

namespace ax {

// parallel(device = gpu) / .par(device = "gpu"): urządzenie zapytania
static bool queryDeviceGpu(Interp& I, const Value& d) {
    std::string dev = isKind(d, Kind::Module) ? as<ModuleObj>(d)->name : I.str(d);
    if (dev == "gpu" || dev == "cuda") return true;
    if (dev == "cpu") return false;
    I.raise("ValueError", "nieznane urządzenie zapytania '" + dev + "' (cpu albo gpu)");
}


static int N(const char* s) { return intern(s); }

Value Interp::makeQuery(const Value& source) {
    if (isKind(source, Kind::Query)) return source;
    auto q = std::make_shared<QueryObj>();
    q->source = source;
    return Value::obj(q);
}

// ======================================================================= wyrażenia zapytań
Value Interp::evalQueryExpr(Node* qn, const EnvRef& env) {
    auto q = std::make_shared<QueryObj>();
    q->source = Value::obj(std::make_shared<ThunkObj>(qn, env));
    q->parallel = qn->flag;
    if (!qn->list2.empty()) {
        Node tmp(NK::Call, qn->line, qn->col);
        tmp.list = qn->list2;
        Args a;
        buildArgs(&tmp, env, a);
        tmp.list.clear();
        if (!a.pos.empty()) raise("TypeError", "parallel(...) przyjmuje tylko argumenty nazwane");
        for (auto& kv : a.kw) {
            const std::string& k = nameOf(kv.first);
            if (k == "threads") q->threads = (int)(kv.second.isInt() ? kv.second.i : 0);
            else if (k == "ordered") q->ordered = truthy(kv.second);
            else if (k == "chunk" || k == "merge" || k == "cancel") {}
            else if (k == "device") {
                q->gpu = queryDeviceGpu(*this, kv.second);
            } else raise("TypeError", "nieznana opcja parallel(): '" + k + "'");
        }
    }
    return Value::obj(q);
}

static void collectRangeValues(Env* row, Env* stop, std::vector<Value>& out) {
    std::vector<Env*> chain;
    for (Env* e = row; e && e != stop; e = e->parent.get()) chain.push_back(e);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        for (auto& v : (*it)->vars) out.push_back(v.v);
}

std::vector<Value> Interp::runThunk(ThunkObj* t) {
    Node* qn = t->query;
    EnvRef base = t->env;
    std::vector<EnvRef> rows;
    bool started = false;
    std::vector<Value> result;
    bool finished = false;
    for (Node* c : qn->list) {
        curLine = c->line;
        switch (c->k) {
            case NK::QFrom: {
                std::vector<EnvRef> next;
                auto expand = [&](const EnvRef& parent) {
                    Value src = eval(c->a, parent);
                    iterate(src, [&](const Value& item) {
                        if (c->type && !checkType(item, c->type, parent, nullptr)) return true;  // from x: T — filtr typu
                        EnvRef e = newEnv(parent);
                        e->define(c->name, item);
                        next.push_back(e);
                        return true;
                    });
                };
                if (!started) { expand(base); started = true; }
                else for (auto& r : rows) expand(r);
                rows = std::move(next);
                break;
            }
            case NK::QWhere: {
                std::vector<EnvRef> next;
                for (auto& r : rows) if (truthy(eval(c->a, r))) next.push_back(r);
                rows = std::move(next);
                break;
            }
            case NK::QLet: {
                std::vector<EnvRef> next;
                for (auto& r : rows) {
                    EnvRef e = newEnv(r);
                    e->define(c->name, eval(c->a, r));
                    next.push_back(e);
                }
                rows = std::move(next);
                break;
            }
            case NK::QJoin: {
                Value src = eval(c->a, base);
                std::vector<Value> inner = toVector(src);
                auto index = std::make_shared<DictObj>();
                std::vector<std::vector<Value>> buckets;
                for (auto& it : inner) {
                    EnvRef ke = newEnv(base);
                    ke->define(c->name, it);
                    Value k = eval(c->c, ke);
                    Value* slot = index->find(k);
                    if (!slot) { index->set(k, Value::integer((int64_t)buckets.size())); buckets.emplace_back(); slot = index->find(k); }
                    buckets[slot->i].push_back(it);
                }
                std::vector<EnvRef> next;
                for (auto& r : rows) {
                    Value k = eval(c->b, r);
                    Value* slot = index->find(k);
                    if (c->name2 >= 0) {                 // join ... into g  (group join)
                        EnvRef e = newEnv(r);
                        e->define(c->name2, mkList(slot ? buckets[slot->i] : std::vector<Value>{}));
                        next.push_back(e);
                        continue;
                    }
                    if (!slot) continue;
                    for (auto& m : buckets[slot->i]) {
                        EnvRef e = newEnv(r);
                        e->define(c->name, m);
                        next.push_back(e);
                    }
                }
                rows = std::move(next);
                break;
            }
            case NK::QOrder: {
                size_t nk = c->list.size();
                std::vector<std::vector<Value>> keys(rows.size());
                for (size_t i = 0; i < rows.size(); i++)
                    for (size_t k = 0; k < nk; k++) keys[i].push_back(eval(c->list[k], rows[i]));
                std::vector<size_t> idx(rows.size());
                std::iota(idx.begin(), idx.end(), 0);
                std::stable_sort(idx.begin(), idx.end(), [&](size_t x, size_t y) {
                    for (size_t k = 0; k < nk; k++) {
                        int cmp = compare(keys[x][k], keys[y][k]);
                        if (c->names[k]) cmp = -cmp;
                        if (cmp) return cmp < 0;
                    }
                    return false;
                });
                std::vector<EnvRef> next;
                for (size_t i : idx) next.push_back(rows[i]);
                rows = std::move(next);
                break;
            }
            case NK::QDistinct: {
                DictObj seen;
                std::vector<EnvRef> next;
                for (auto& r : rows) {
                    Value key;
                    if (c->a) key = eval(c->a, r);
                    else { std::vector<Value> vals; collectRangeValues(r.get(), base.get(), vals); key = mkTuple(vals); }
                    if (seen.find(key)) continue;
                    seen.set(key, Value());
                    next.push_back(r);
                }
                rows = std::move(next);
                break;
            }
            case NK::QTake: case NK::QSkip: {
                bool take = c->k == NK::QTake;
                std::vector<EnvRef> next;
                if (c->flag) {  // take while / skip while
                    size_t i = 0;
                    while (i < rows.size() && truthy(eval(c->a, rows[i]))) i++;
                    if (take) next.assign(rows.begin(), rows.begin() + i);
                    else next.assign(rows.begin() + i, rows.end());
                } else {
                    Value nv = eval(c->a, base);
                    if (!nv.isInt()) raise("TypeError", "take/skip wymaga liczby całkowitej");
                    size_t n = (size_t)std::max<int64_t>(0, nv.i);
                    n = std::min(n, rows.size());
                    if (take) next.assign(rows.begin(), rows.begin() + n);
                    else next.assign(rows.begin() + n, rows.end());
                }
                rows = std::move(next);
                break;
            }
            case NK::QSelect: {
                std::vector<Value> vals;
                vals.reserve(rows.size());
                for (auto& r : rows) vals.push_back(eval(c->a, r));
                if (c->name2 >= 0) {
                    rows.clear();
                    for (auto& v : vals) { EnvRef e = newEnv(base); e->define(c->name2, v); rows.push_back(e); }
                } else { result = std::move(vals); finished = true; }
                break;
            }
            case NK::QGroup: {
                auto index = std::make_shared<DictObj>();
                std::vector<Ref> groups;
                for (auto& r : rows) {
                    Value k = eval(c->b, r);
                    Value* slot = index->find(k);
                    GroupObj* g;
                    if (!slot) {
                        auto ng = std::make_shared<GroupObj>();
                        ng->key = k;
                        index->set(k, Value::integer((int64_t)groups.size()));
                        groups.push_back(ng);
                        g = ng.get();
                    } else g = static_cast<GroupObj*>(groups[slot->i].get());
                    g->items.push_back(eval(c->a, r));
                }
                std::vector<Value> vals;
                for (auto& g : groups) vals.push_back(Value::obj(g));
                if (c->name2 >= 0) {
                    rows.clear();
                    for (auto& v : vals) { EnvRef e = newEnv(base); e->define(c->name2, v); rows.push_back(e); }
                } else { result = std::move(vals); finished = true; }
                break;
            }
            default: raise("SyntaxError", "nieznana klauzula zapytania");
        }
        if (finished) break;
    }
    return result;
}

// ======================================================================= potok metod
static bool positional(QOp op) {
    switch (op) {
        case QOp::Take: case QOp::Skip: case QOp::TakeWhile: case QOp::SkipWhile: case QOp::TakeLast:
        case QOp::SkipLast: case QOp::Zip: case QOp::Enumerate: case QOp::Chunk: case QOp::Window: return true;
        default: return false;
    }
}

std::vector<Value> Interp::materialize(QueryObj* q) {
    std::vector<Value> items;
    if (isKind(q->source, Kind::Thunk)) items = runThunk(as<ThunkObj>(q->source));
    else items = toVector(q->source);
    bool sorted = false;
    for (size_t si = 0; si < q->steps.size(); si++) {
        QueryStep& st = q->steps[si];
        if (q->parallel && !q->ordered && !sorted && positional(st.op))
            raise("QueryOrderError", "operator zależny od kolejności w zapytaniu równoległym bez 'ordered' — użyj .par(ordered = true), .ordered() lub orderby");
        std::vector<Value> out;
        switch (st.op) {
            case QOp::Where:
                for (auto& x : items) if (truthy(call1(st.f1, x))) out.push_back(x);
                break;
            case QOp::Select:
                out.reserve(items.size());
                for (auto& x : items) out.push_back(call1(st.f1, x));
                break;
            case QOp::SelectMany:
                for (auto& x : items) {
                    Value sub = call1(st.f1, x);
                    iterate(sub, [&](const Value& y) { out.push_back(st.f2.isNone() ? y : call2(st.f2, x, y)); return true; });
                }
                break;
            case QOp::OrderBy: {
                std::vector<QueryStep*> keys{&st};
                while (si + 1 < q->steps.size() && q->steps[si + 1].op == QOp::ThenBy) keys.push_back(&q->steps[++si]);
                std::vector<std::vector<Value>> kv(items.size());
                for (size_t i = 0; i < items.size(); i++)
                    for (auto* k : keys) kv[i].push_back(k->f1.isNone() ? items[i] : call1(k->f1, items[i]));
                std::vector<size_t> idx(items.size());
                std::iota(idx.begin(), idx.end(), 0);
                std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
                    for (size_t k = 0; k < keys.size(); k++) {
                        int c = compare(kv[a][k], kv[b][k]);
                        if (keys[k]->desc) c = -c;
                        if (c) return c < 0;
                    }
                    return false;
                });
                for (size_t i : idx) out.push_back(items[i]);
                sorted = true;
                break;
            }
            case QOp::ThenBy: raise("QueryError", "then_by() musi następować po order_by()");
            case QOp::Distinct: case QOp::DistinctBy: {
                DictObj seen;
                for (auto& x : items) {
                    Value k = st.op == QOp::DistinctBy ? call1(st.f1, x) : x;
                    hashValue(k);
                    if (seen.find(k)) continue;
                    seen.set(k, Value());
                    out.push_back(x);
                }
                break;
            }
            case QOp::Take: {
                size_t n = (size_t)std::max<int64_t>(0, st.n);
                out.assign(items.begin(), items.begin() + std::min(n, items.size()));
                break;
            }
            case QOp::Skip: {
                size_t n = (size_t)std::max<int64_t>(0, st.n);
                if (n < items.size()) out.assign(items.begin() + n, items.end());
                break;
            }
            case QOp::TakeLast: {
                size_t n = std::min((size_t)std::max<int64_t>(0, st.n), items.size());
                out.assign(items.end() - n, items.end());
                break;
            }
            case QOp::SkipLast: {
                size_t n = std::min((size_t)std::max<int64_t>(0, st.n), items.size());
                out.assign(items.begin(), items.end() - n);
                break;
            }
            case QOp::TakeWhile:
                for (auto& x : items) { if (!truthy(call1(st.f1, x))) break; out.push_back(x); }
                break;
            case QOp::SkipWhile: {
                size_t i = 0;
                while (i < items.size() && truthy(call1(st.f1, items[i]))) i++;
                out.assign(items.begin() + i, items.end());
                break;
            }
            case QOp::Reverse: out.assign(items.rbegin(), items.rend()); break;
            case QOp::Concat: {
                out = items;
                auto other = toVector(st.f1);
                out.insert(out.end(), other.begin(), other.end());
                break;
            }
            case QOp::Union: case QOp::Intersect: case QOp::Difference: {
                auto other = toVector(st.f1);
                auto key = [&](const Value& x) { Value k = st.f2.isNone() ? x : call1(st.f2, x); hashValue(k); return k; };
                DictObj otherKeys, seen;
                for (auto& x : other) otherKeys.set(key(x), Value());
                if (st.op == QOp::Union) {
                    for (auto& x : items) { Value k = key(x); if (!seen.find(k)) { seen.set(k, Value()); out.push_back(x); } }
                    for (auto& x : other) { Value k = key(x); if (!seen.find(k)) { seen.set(k, Value()); out.push_back(x); } }
                } else {
                    bool want = st.op == QOp::Intersect;
                    for (auto& x : items) {
                        Value k = key(x);
                        if ((otherKeys.find(k) != nullptr) == want && !seen.find(k)) { seen.set(k, Value()); out.push_back(x); }
                    }
                }
                break;
            }
            case QOp::Zip: {
                auto other = toVector(st.f1);
                size_t n = std::min(items.size(), other.size());
                for (size_t i = 0; i < n; i++) out.push_back(st.f2.isNone() ? mkTuple({items[i], other[i]}) : call2(st.f2, items[i], other[i]));
                break;
            }
            case QOp::Enumerate:
                for (size_t i = 0; i < items.size(); i++) out.push_back(mkTuple({Value::integer(st.n + (int64_t)i), items[i]}));
                break;
            case QOp::Chunk: {
                if (st.n <= 0) raise("ValueError", "chunk(n) wymaga n > 0");
                for (size_t i = 0; i < items.size(); i += st.n)
                    out.push_back(mkList(std::vector<Value>(items.begin() + i, items.begin() + std::min(items.size(), i + (size_t)st.n))));
                break;
            }
            case QOp::Window: {
                if (st.n <= 0) raise("ValueError", "window(n) wymaga n > 0");
                for (size_t i = 0; i + st.n <= items.size(); i++)
                    out.push_back(mkList(std::vector<Value>(items.begin() + i, items.begin() + i + st.n)));
                break;
            }
            case QOp::Flatten:
                for (auto& x : items) {
                    if (isKind(x, Kind::Str) || !x.isObj()) { out.push_back(x); continue; }
                    iterate(x, [&](const Value& y) { out.push_back(y); return true; });
                }
                break;
            case QOp::OfType:
                for (auto& x : items) if (isInstance(x, as<ClassObj>(st.f1))) out.push_back(x);
                break;
            case QOp::GroupBy: {
                DictObj index;
                std::vector<std::shared_ptr<GroupObj>> groups;
                for (auto& x : items) {
                    Value k = call1(st.f1, x);
                    hashValue(k);
                    Value* slot = index.find(k);
                    if (!slot) {
                        auto g = std::make_shared<GroupObj>();
                        g->key = k;
                        index.set(k, Value::integer((int64_t)groups.size()));
                        groups.push_back(g);
                        slot = index.find(k);
                    }
                    groups[slot->i]->items.push_back(st.f2.isNone() ? x : call1(st.f2, x));
                }
                for (auto& g : groups) {
                    Value gv = Value::obj(g);
                    out.push_back(st.f3.isNone() ? gv : call2(st.f3, g->key, gv));
                }
                break;
            }
            case QOp::Join: case QOp::GroupJoin: {
                // f1 = inner, f2 = klucz zewnętrzny, f3 = klucz wewnętrzny, f4 = wynik; n: 1 = left join
                auto inner = toVector(st.f1);
                DictObj index;
                std::vector<std::vector<Value>> buckets;
                for (auto& y : inner) {
                    Value k = call1(st.f3, y);
                    hashValue(k);
                    Value* slot = index.find(k);
                    if (!slot) { index.set(k, Value::integer((int64_t)buckets.size())); buckets.emplace_back(); slot = index.find(k); }
                    buckets[slot->i].push_back(y);
                }
                for (auto& x : items) {
                    Value k = call1(st.f2, x);
                    Value* slot = index.find(k);
                    if (st.op == QOp::GroupJoin) {
                        Value g = mkList(slot ? buckets[slot->i] : std::vector<Value>{});
                        out.push_back(st.f4.isNone() ? mkTuple({x, g}) : call2(st.f4, x, g));
                        continue;
                    }
                    if (!slot) {
                        if (st.n == 1) out.push_back(st.f4.isNone() ? mkTuple({x, Value()}) : call2(st.f4, x, Value()));
                        continue;
                    }
                    for (auto& y : buckets[slot->i]) out.push_back(st.f4.isNone() ? mkTuple({x, y}) : call2(st.f4, x, y));
                }
                break;
            }
        }
        items = std::move(out);
    }
    return items;
}

// ======================================================================= metody
enum class QM {
    Where, Select, SelectMany, OrderBy, OrderByDesc, ThenBy, ThenByDesc, Distinct, DistinctBy, Take, Skip,
    TakeWhile, SkipWhile, TakeLast, SkipLast, Reverse, Concat, Union, Intersect, Difference, Zip, Enumerate,
    Chunk, Window, Flatten, OfType, GroupBy, Join, GroupJoin, LeftJoin,
    ToList, ToSet, ToDict, ToTuple, ToLookup, Count, Sum, Min, Max, MinBy, MaxBy, Average, Aggregate,
    Any, All, Contains, First, FirstOr, Last, LastOr, Single, SingleOr, ElementAt, ForEach,
    Par, Seq, Ordered, Unordered, WithCancel, Cache, Len
};

static const std::unordered_map<int, QM>& qmTable() {
    static std::unordered_map<int, QM> t = {
        {N("where"), QM::Where}, {N("select"), QM::Select}, {N("select_many"), QM::SelectMany},
        {N("order_by"), QM::OrderBy}, {N("order_by_desc"), QM::OrderByDesc}, {N("then_by"), QM::ThenBy},
        {N("then_by_desc"), QM::ThenByDesc}, {N("distinct"), QM::Distinct}, {N("distinct_by"), QM::DistinctBy},
        {N("take"), QM::Take}, {N("skip"), QM::Skip}, {N("take_while"), QM::TakeWhile}, {N("skip_while"), QM::SkipWhile},
        {N("take_last"), QM::TakeLast}, {N("skip_last"), QM::SkipLast}, {N("reverse"), QM::Reverse},
        {N("concat"), QM::Concat}, {N("union"), QM::Union}, {N("intersect"), QM::Intersect},
        {N("difference"), QM::Difference}, {N("zip"), QM::Zip}, {N("enumerate"), QM::Enumerate},
        {N("chunk"), QM::Chunk}, {N("window"), QM::Window}, {N("flatten"), QM::Flatten}, {N("of_type"), QM::OfType},
        {N("group_by"), QM::GroupBy}, {N("join"), QM::Join}, {N("group_join"), QM::GroupJoin}, {N("left_join"), QM::LeftJoin},
        {N("to_list"), QM::ToList}, {N("to_set"), QM::ToSet}, {N("to_dict"), QM::ToDict}, {N("to_tuple"), QM::ToTuple},
        {N("to_lookup"), QM::ToLookup}, {N("count"), QM::Count}, {N("sum"), QM::Sum}, {N("min"), QM::Min},
        {N("max"), QM::Max}, {N("min_by"), QM::MinBy}, {N("max_by"), QM::MaxBy}, {N("average"), QM::Average},
        {N("aggregate"), QM::Aggregate}, {N("any"), QM::Any}, {N("all"), QM::All}, {N("contains"), QM::Contains},
        {N("first"), QM::First}, {N("first_or"), QM::FirstOr}, {N("last"), QM::Last}, {N("last_or"), QM::LastOr},
        {N("single"), QM::Single}, {N("single_or"), QM::SingleOr}, {N("element_at"), QM::ElementAt},
        {N("for_each"), QM::ForEach}, {N("par"), QM::Par}, {N("seq"), QM::Seq}, {N("ordered"), QM::Ordered},
        {N("unordered"), QM::Unordered}, {N("with_cancel"), QM::WithCancel}, {N("cache"), QM::Cache}, {N("len"), QM::Len},
    };
    return t;
}

Value Interp::queryMethod(const Value& self, int name, Args& a, bool& found) {
    auto& tbl = qmTable();
    auto it = tbl.find(name);
    if (it == tbl.end()) { found = false; return Value(); }
    // tylko obiekty iterowalne
    if (!self.isObj()) { found = false; return Value(); }
    switch (self.o->kind) {
        case Kind::Instance: {
            static int itn = N("__iter__"), nx = N("__next__"), ga = N("__getattr__");
            if (as<InstanceObj>(self)->cls->lookup(ga)) { found = false; return Value(); }   // atrybuty dynamiczne mają pierwszeństwo
            if (!findInstanceMethod(as<InstanceObj>(self), itn) && !findInstanceMethod(as<InstanceObj>(self), nx)) { found = false; return Value(); }
            break;
        }
        case Kind::Function: case Kind::Builtin: case Kind::BoundMethod: case Kind::Module: case Kind::Task:
        case Kind::TypeAlias: found = false; return Value();
        case Kind::Class: if (as<ClassObj>(self)->flavor != ClassFlavor::Enum) { found = false; return Value(); } break;
        default: break;
    }
    found = true;
    QM m = it->second;
    const std::string& mname = nameOf(name);
    Value qv = makeQuery(self);
    QueryObj* q = as<QueryObj>(qv);

    auto arg = [&](size_t i) -> Value {
        if (i >= a.pos.size()) raise("TypeError", mname + "(): za mało argumentów");
        return a.pos[i];
    };
    auto opt = [&](size_t i, const char* kw) -> Value {
        if (i < a.pos.size()) return a.pos[i];
        if (kw) if (const Value* v = a.getKw(N(kw))) return *v;
        return Value();
    };
    auto intArg = [&](size_t i) -> int64_t {
        Value v = arg(i);
        if (!v.isInt()) raise("TypeError", mname + "() wymaga liczby całkowitej");
        return v.i;
    };
    auto withStep = [&](QOp op, Value f1 = Value(), Value f2 = Value(), Value f3 = Value(), Value f4 = Value(), int64_t n = 0, bool desc = false) {
        auto nq = std::make_shared<QueryObj>(*q);
        QueryStep st;
        st.op = op; st.f1 = f1; st.f2 = f2; st.f3 = f3; st.f4 = f4; st.n = n; st.desc = desc;
        nq->steps.push_back(st);
        return Value::obj(nq);
    };
    auto checkOrdered = [&]() {
        if (q->parallel && !q->ordered) {
            bool sorted = false;
            for (auto& s : q->steps) if (s.op == QOp::OrderBy) sorted = true;
            if (!sorted) raise("QueryOrderError", mname + "() w zapytaniu równoległym bez 'ordered' — użyj .par(ordered = true) lub .ordered()");
        }
    };

    switch (m) {
        // ---------------------------------------------------- operatory leniwe
        case QM::Where: return withStep(QOp::Where, arg(0));
        case QM::Select: return withStep(QOp::Select, arg(0));
        case QM::SelectMany: return withStep(QOp::SelectMany, arg(0), opt(1, "result"));
        case QM::OrderBy: return withStep(QOp::OrderBy, opt(0, "key"), {}, {}, {}, 0, truthy(opt(1, "desc")));
        case QM::OrderByDesc: return withStep(QOp::OrderBy, opt(0, "key"), {}, {}, {}, 0, true);
        case QM::ThenBy: case QM::ThenByDesc: {
            if (q->steps.empty() || (q->steps.back().op != QOp::OrderBy && q->steps.back().op != QOp::ThenBy))
                raise("QueryError", mname + "() musi następować bezpośrednio po order_by()");
            return withStep(QOp::ThenBy, opt(0, "key"), {}, {}, {}, 0, m == QM::ThenByDesc);
        }
        case QM::Distinct: return a.pos.empty() ? withStep(QOp::Distinct) : withStep(QOp::DistinctBy, arg(0));
        case QM::DistinctBy: return withStep(QOp::DistinctBy, arg(0));
        case QM::Take: return withStep(QOp::Take, {}, {}, {}, {}, intArg(0));
        case QM::Skip: return withStep(QOp::Skip, {}, {}, {}, {}, intArg(0));
        case QM::TakeWhile: return withStep(QOp::TakeWhile, arg(0));
        case QM::SkipWhile: return withStep(QOp::SkipWhile, arg(0));
        case QM::TakeLast: return withStep(QOp::TakeLast, {}, {}, {}, {}, intArg(0));
        case QM::SkipLast: return withStep(QOp::SkipLast, {}, {}, {}, {}, intArg(0));
        case QM::Reverse: return withStep(QOp::Reverse);
        case QM::Concat: return withStep(QOp::Concat, arg(0));
        case QM::Union: return withStep(QOp::Union, arg(0), opt(1, "key"));
        case QM::Intersect: return withStep(QOp::Intersect, arg(0), opt(1, "key"));
        case QM::Difference: return withStep(QOp::Difference, arg(0), opt(1, "key"));
        case QM::Zip: return withStep(QOp::Zip, arg(0), opt(1, "result"));
        case QM::Enumerate: { Value s = opt(0, "start"); return withStep(QOp::Enumerate, {}, {}, {}, {}, s.isInt() ? s.i : 0); }
        case QM::Chunk: return withStep(QOp::Chunk, {}, {}, {}, {}, intArg(0));
        case QM::Window: return withStep(QOp::Window, {}, {}, {}, {}, intArg(0));
        case QM::Flatten: return withStep(QOp::Flatten);
        case QM::OfType: {
            Value c = arg(0);
            if (!isKind(c, Kind::Class)) raise("TypeError", "of_type() wymaga typu");
            return withStep(QOp::OfType, c);
        }
        case QM::GroupBy: return withStep(QOp::GroupBy, arg(0), opt(1, "element"), opt(2, "result"));
        case QM::Join: case QM::LeftJoin:
            return withStep(QOp::Join, arg(0), arg(1), arg(2), opt(3, "result"), m == QM::LeftJoin ? 1 : 0);
        case QM::GroupJoin: return withStep(QOp::GroupJoin, arg(0), arg(1), arg(2), opt(3, "result"));
        // ---------------------------------------------------- tryb wykonania
        case QM::Par: {
            auto nq = std::make_shared<QueryObj>(*q);
            nq->parallel = true;
            for (auto& kv : a.kw) {
                const std::string& k = nameOf(kv.first);
                if (k == "threads") nq->threads = kv.second.isInt() ? (int)kv.second.i : 0;
                else if (k == "ordered") nq->ordered = truthy(kv.second);
                else if (k == "chunk" || k == "merge" || k == "cancel") {}
                else if (k == "device") {
                    nq->gpu = queryDeviceGpu(*this, kv.second);
                } else raise("TypeError", "par(): nieznana opcja '" + k + "'");
            }
            return Value::obj(nq);
        }
        case QM::Seq: { auto nq = std::make_shared<QueryObj>(*q); nq->parallel = false; return Value::obj(nq); }
        case QM::Ordered: { auto nq = std::make_shared<QueryObj>(*q); nq->ordered = true; return Value::obj(nq); }
        case QM::Unordered: { auto nq = std::make_shared<QueryObj>(*q); nq->ordered = false; return Value::obj(nq); }
        case QM::WithCancel: return qv;
        case QM::Cache: { auto nq = std::make_shared<QueryObj>(); nq->source = mkList(materialize(q)); nq->parallel = q->parallel; nq->ordered = q->ordered; return Value::obj(nq); }
        default: break;
    }

    // ---------------------------------------------------- operatory kończące (materializacja)
    // agregaty tensora bez etapów pośrednich: liczone na urządzeniu tensora (GPU: redukcja w kernelu)
    if (gpuIsTensor(q->source) && q->steps.empty() && a.pos.empty() && a.kw.empty() &&
        (m == QM::Sum || m == QM::Min || m == QM::Max || m == QM::Average || m == QM::Count || m == QM::Len)) {
        if (m == QM::Count || m == QM::Len) return call(getAttr(q->source, intern("numel")), a);
        const char* mn = m == QM::Sum ? "sum" : m == QM::Min ? "min" : m == QM::Max ? "max" : "mean";
        return call(getAttr(q->source, intern(mn)), a);
    }
    std::vector<Value> items = materialize(q);
    Value pred = opt(0, nullptr);
    switch (m) {
        case QM::ToList: return mkList(items);
        case QM::ToTuple: return mkTuple(items);
        case QM::Len: return Value::integer((int64_t)items.size());
        case QM::ToSet: {
            auto s = std::make_shared<SetObj>();
            for (auto& x : items) { hashValue(x); s->d.set(x, Value()); }
            return Value::obj(s);
        }
        case QM::ToDict: {
            auto d = std::make_shared<DictObj>();
            Value kf = opt(0, "key"), vf = opt(1, "value");
            for (auto& x : items) {
                Value k, v;
                if (kf.isNone()) {
                    auto pair = toVector(x);
                    if (pair.size() != 2) raise("ValueError", "to_dict() bez argumentów wymaga par (klucz, wartość)");
                    k = pair[0]; v = pair[1];
                } else { k = call1(kf, x); v = vf.isNone() ? x : call1(vf, x); }
                hashValue(k);
                d->set(k, v);
            }
            return Value::obj(d);
        }
        case QM::ToLookup: {
            auto d = std::make_shared<DictObj>();
            Value kf = arg(0), vf = opt(1, "value");
            for (auto& x : items) {
                Value k = call1(kf, x);
                hashValue(k);
                Value* slot = d->find(k);
                if (!slot) { d->set(k, mkList()); slot = d->find(k); }
                as<ListObj>(*slot)->items.push_back(vf.isNone() ? x : call1(vf, x));
            }
            return Value::obj(d);
        }
        case QM::Count: {
            if (pred.isNone()) return Value::integer((int64_t)items.size());
            int64_t n = 0;
            for (auto& x : items) if (truthy(call1(pred, x))) n++;
            return Value::integer(n);
        }
        case QM::Sum: {
            Value acc = Value::integer(0);
            for (auto& x : items) acc = binop(OP_ADD, acc, pred.isNone() ? x : call1(pred, x));
            return acc;
        }
        case QM::Average: {
            if (items.empty()) raise("ValueError", "average() pustej sekwencji");
            Value acc = Value::flt(0);
            for (auto& x : items) acc = binop(OP_ADD, acc, pred.isNone() ? x : call1(pred, x));
            return Value::flt(acc.num() / (double)items.size());
        }
        case QM::Min: case QM::Max: case QM::MinBy: case QM::MaxBy: {
            if (items.empty()) {
                if (const Value* d = a.getKw(N("default"))) return *d;
                raise("ValueError", mname + "() pustej sekwencji");
            }
            bool isMin = m == QM::Min || m == QM::MinBy;
            bool by = m == QM::MinBy || m == QM::MaxBy;
            if (by && pred.isNone()) raise("TypeError", mname + "() wymaga funkcji klucza");
            Value best = items[0];
            Value bestKey = pred.isNone() ? best : call1(pred, best);
            for (size_t i = 1; i < items.size(); i++) {
                Value k = pred.isNone() ? items[i] : call1(pred, items[i]);
                int c = compare(k, bestKey);
                if (isMin ? c < 0 : c > 0) { best = items[i]; bestKey = k; }
            }
            return by ? best : bestKey;
        }
        case QM::Aggregate: {
            if (a.pos.empty()) raise("TypeError", "aggregate() wymaga funkcji");
            if (a.pos.size() == 1) {
                if (items.empty()) raise("ValueError", "aggregate() pustej sekwencji bez wartości początkowej");
                Value acc = items[0];
                for (size_t i = 1; i < items.size(); i++) acc = call2(a.pos[0], acc, items[i]);
                return acc;
            }
            Value acc = a.pos[0];
            for (auto& x : items) acc = call2(a.pos[1], acc, x);
            return acc;
        }
        case QM::Any:
            if (pred.isNone()) return Value::boolean(!items.empty());
            for (auto& x : items) if (truthy(call1(pred, x))) return Value::boolean(true);
            return Value::boolean(false);
        case QM::All:
            for (auto& x : items) if (!truthy(call1(arg(0), x))) return Value::boolean(false);
            return Value::boolean(true);
        case QM::Contains:
            for (auto& x : items) if (equals(x, arg(0))) return Value::boolean(true);
            return Value::boolean(false);
        case QM::First: case QM::FirstOr: case QM::Last: case QM::LastOr: case QM::Single: case QM::SingleOr: {
            checkOrdered();
            bool orDefault = m == QM::FirstOr || m == QM::LastOr || m == QM::SingleOr;
            Value deflt = orDefault ? opt(0, "default") : Value();
            Value p = orDefault ? opt(1, "pred") : pred;
            std::vector<Value> match;
            for (auto& x : items) if (p.isNone() || truthy(call1(p, x))) match.push_back(x);
            if (m == QM::Single || m == QM::SingleOr) {
                if (match.size() > 1) raise("QueryError", mname + "(): więcej niż jeden pasujący element");
            }
            if (match.empty()) {
                if (orDefault) return deflt;
                raise("QueryError", mname + "(): brak pasującego elementu");
            }
            return (m == QM::Last || m == QM::LastOr) ? match.back() : match.front();
        }
        case QM::ElementAt: {
            checkOrdered();
            int64_t i = intArg(0);
            if (i < 0) i += (int64_t)items.size();
            if (i < 0 || i >= (int64_t)items.size()) raise("IndexError", "element_at(): indeks poza zakresem");
            return items[i];
        }
        case QM::ForEach:
            for (auto& x : items) call1(arg(0), x);
            return Value();
        default: break;
    }
    raise("QueryError", "nieobsługiwana metoda zapytania '" + mname + "'");
}

} // namespace ax
