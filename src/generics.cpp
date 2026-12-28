// Axiom — typy generyczne w stylu C#:
//   List<int>, Dict<str, Osoba>, Set<T>           — kolekcje z kontrolą typu elementów
//   class Box<T> { ... }   Box<int>(5)            — klasy / struktury / interfejsy generyczne
//   fun(T) maks<T: Porownywalny>(a: T, b: T)      — funkcje i metody generyczne (z wnioskowaniem)
// Parametr typu jest w czasie wykonania zmienną zawierającą TypeAliasObj (typ + środowisko),
// więc zwykłe sprawdzanie adnotacji (checkType) rozwiązuje `T` tak jak każdą inną nazwę typu.
#include "interp.h"
#include "cuda.h"
#include <algorithm>

namespace ax {

static TypeNode* namedType(const std::string& n) { auto* t = new TypeNode(); t->name = n; return t; }

static Var* findVar(const EnvRef& env, int id) {
    for (Env* e = env.get(); e; e = e->parent.get()) if (Var* v = e->find(id)) return v;
    return nullptr;
}

static int lastSegment(const std::string& n) {
    size_t d = n.rfind('.');
    return intern(d == std::string::npos ? n : n.substr(d + 1));
}

Value Interp::anyType() {
    static TypeNode* anyNode = namedType("any");
    static Value v = Value::obj(makeObj<TypeAliasObj>("any", anyNode, builtins));
    return v;
}

// Typ jako wartość powiązania (TypeAlias) dla klasy znanej w czasie wykonania.
Value Interp::aliasForClass(ClassObj* c, const Ref& ref) {
    if (c->flavor == ClassFlavor::Builtin && builtins->find(intern(c->name)))
        return Value::obj(makeObj<TypeAliasObj>(c->name, namedType(c->name), builtins));
    EnvRef e = newEnv(builtins, false);
    e->define(intern(c->name), Value::obj(ref));
    return Value::obj(makeObj<TypeAliasObj>(c->name, namedType(c->name), e));
}

static const char* collectionName(const std::string& n) {
    if (n == "list" || n == "List") return "List";
    if (n == "dict" || n == "Dict") return "Dict";
    if (n == "set" || n == "Set") return "Set";
    if (n == "tuple" || n == "Tuple") return "Tuple";
    return nullptr;
}

// Postać kanoniczna typu: nazwy rozwiązane w środowisku (T -> int, i32 -> int, List -> List).
// Nazwy typów liczbowych zachowywane w postaci do wyświetlania (Para<str, f64>, nie Para<str, float>).
static bool primitiveSpelling(const std::string& n) {
    static const char* names[] = {"i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f16", "bf16", "f32", "f64",
                                  "char", nullptr};
    for (int i = 0; names[i]; i++) if (n == names[i]) return true;
    return false;
}

std::string Interp::canonType(TypeNode* t, const EnvRef& env, int depth, bool display) {
    if (!t) return "any";
    std::string s;
    if (!t->alts.empty()) {
        for (size_t i = 0; i < t->alts.size(); i++) { if (i) s += " | "; s += canonType(t->alts[i], env, depth + 1, display); }
    } else if (t->name == "&") {
        for (size_t i = 0; i < t->args.size(); i++) { if (i) s += " + "; s += canonType(t->args[i], env, depth + 1, display); }
    } else {
        const std::string& n = t->name;
        s = n;
        if (depth < 32 && !n.empty() && !std::isdigit((unsigned char)n[0]) && n != "?" && n != "any" &&
            !(display && primitiveSpelling(n))) {
            if (Var* v = findVar(env, lastSegment(n))) {
                if (isKind(v->v, Kind::TypeAlias)) {
                    auto* al = as<TypeAliasObj>(v->v);
                    s = canonType(al->type, al->env ? al->env : env, depth + 1, display);
                } else if (isKind(v->v, Kind::Class)) {
                    s = as<ClassObj>(v->v)->name;
                }
            }
        }
        if (const char* c = collectionName(s)) s = c;
        if (!t->args.empty()) {
            s += "<";
            for (size_t i = 0; i < t->args.size(); i++) { if (i) s += ", "; s += canonType(t->args[i], env, depth + 1, display); }
            s += ">";
        }
    }
    if (t->optional) s += "?";
    return s;
}

std::string Interp::bindingCanon(const Value& b) {
    if (!isKind(b, Kind::TypeAlias)) return "any";
    auto* al = as<TypeAliasObj>(b);
    return canonType(al->type, al->env ? al->env : builtins);
}

bool Interp::matchesBinding(const Value& x, const Value& b, Value* conv) {
    if (!isKind(b, Kind::TypeAlias)) return true;
    auto* al = as<TypeAliasObj>(b);
    return checkType(x, al->type, al->env ? al->env : builtins, conv);
}

// Klasa, na którą wskazuje typ (albo nullptr: any, typ wbudowany bez klasy, nieznany).
ClassObj* Interp::resolveClass(TypeNode* t, const EnvRef& env, int depth) {
    if (!t || !t->alts.empty() || depth > 32) return nullptr;
    Var* v = findVar(env, lastSegment(t->name));
    if (!v) return nullptr;
    if (isKind(v->v, Kind::Class)) return as<ClassObj>(v->v);
    if (isKind(v->v, Kind::TypeAlias)) {
        auto* al = as<TypeAliasObj>(v->v);
        return resolveClass(al->type, al->env ? al->env : env, depth + 1);
    }
    return nullptr;
}

// <T: Ograniczenie> — argument typu musi być ograniczeniem, jego podklasą albo spełniać interfejs.
void Interp::checkConstraint(const std::string& owner, int param, TypeNode* constraint, const EnvRef& cenv, const Value& binding) {
    if (!constraint) return;
    if (constraint->name == "&") {   // T: A + B — wszystkie ograniczenia naraz
        for (TypeNode* c : constraint->args) checkConstraint(owner, param, c, cenv, binding);
        return;
    }
    ClassObj* K = resolveClass(constraint, cenv);
    if (!K) raise("TypeError", owner + ": nieznane ograniczenie '" + canonType(constraint, cenv) + "' parametru " + nameOf(param));
    if (!isKind(binding, Kind::TypeAlias)) return;
    auto* al = as<TypeAliasObj>(binding);
    if (al->type->name == "any") return;
    ClassObj* A = resolveClass(al->type, al->env ? al->env : builtins);
    if (!A) return;
    bool ok = A == K || A->isSubclassOf(K);
    if (!ok && K->flavor == ClassFlavor::Interface) {
        ok = true;
        for (int m : K->interfaceMethods) if (!A->lookup(m)) { ok = false; break; }
    }
    if (!ok)
        raise("TypeError", owner + ": typ " + A->name + " nie spełnia ograniczenia " + nameOf(param) + ": " + K->name);
}

// Wszystkie powiązania parametrów typu widoczne w klasie (z całego MRO). Niepowiązane = any.
const TypeBindings& Interp::classBindings(ClassObj* c) {
    if (c->bindingsBuilt) return c->allBindings;
    c->bindingsBuilt = true;
    for (ClassObj* k : c->mro) {
        if (k->genericBase || k->typeParams.empty()) continue;
        for (int p : k->typeParams) {
            bool dup = false;
            for (auto& b : c->allBindings) if (b.first == p) dup = true;
            if (dup) continue;
            Value bv = anyType();
            for (ClassObj* s : c->mro) {
                if (s->genericBase != k) continue;
                for (auto& tb : s->typeBindings) if (tb.first == p) bv = tb.second;
                break;
            }
            c->allBindings.emplace_back(p, bv);
        }
    }
    return c->allBindings;
}

EnvRef Interp::classTypeEnv(ClassObj* c) {
    if (c->typeEnv) return c->typeEnv;
    const TypeBindings& b = classBindings(c);
    if (b.empty() || !c->defEnv) return c->typeEnv = c->defEnv;
    EnvRef e = newEnv(c->defEnv, false);
    for (auto& x : b) e->define(x.first, x.second);
    return c->typeEnv = e;
}

TagRef Interp::makeTag(const Value& binding) {
    auto tag = std::make_shared<TypeTag>();
    auto* al = as<TypeAliasObj>(binding);
    tag->type = al->type;
    tag->env = al->env ? al->env : builtins;
    tag->canon = canonType(tag->type, tag->env);
    return tag;
}

Value Interp::checkElem(const TagRef& tag, const Value& v, const char* what) {
    if (!tag || tag->canon == "any") return v;
    return coerce(v, tag->type, tag->env, what);
}

// ---------------------------------------------------------------- List<T>, Dict<K, V>, Set<T>
static Value typedCollectionCtor(Interp& I, Value self, Args& a) {
    auto* spec = as<ClassObj>(self);
    ClassObj* base = spec->genericBase;
    Value v = I.hard(base->ctor(I, Value(), a));
    auto& b = spec->typeBindings;
    if (isKind(v, Kind::List)) {
        auto* l = as<ListObj>(v);
        l->elem = I.makeTag(b[0].second);
        for (auto& x : l->items) x = I.checkElem(l->elem, x, "element List");
    } else if (isKind(v, Kind::Dict)) {
        auto* d = as<DictObj>(v);
        d->keyT = I.makeTag(b[0].second);
        d->valT = I.makeTag(b[1].second);
        for (size_t i = 0; i < d->entries.size(); i++) {
            if (!d->alive[i]) continue;
            I.checkElem(d->keyT, d->entries[i].first, "klucz Dict");
            d->entries[i].second = I.checkElem(d->valT, d->entries[i].second, "wartość Dict");
        }
    } else if (isKind(v, Kind::Set)) {
        auto* s = as<SetObj>(v);
        s->elem = I.makeTag(b[0].second);
        s->d.each([&](const Value& k, const Value&) { I.checkElem(s->elem, k, "element Set"); });
    }
    return v;
}

// Box<int>, List<str>, maks<f64>, obj.metoda<T> — specjalizacja wartości typem.
Value Interp::specialize(const Value& target, const std::vector<TypeNode*>& targs, const EnvRef& env) {
    std::vector<Value> binds;
    for (size_t i = 0; i < targs.size(); i++)
        binds.push_back(Value::obj(makeObj<TypeAliasObj>(canonType(targs[i], env), targs[i], env)));
    return specializeBound(target, binds);
}

// Specjalizacja powiązaniami typów (TypeAlias: typ + środowisko) — z jawnych argumentów albo wnioskowania.
Value Interp::specializeBound(const Value& target, const std::vector<Value>& binds) {
    std::string key, shown;
    for (size_t i = 0; i < binds.size(); i++) {
        auto* al = as<TypeAliasObj>(binds[i]);
        EnvRef e = al->env ? al->env : builtins;
        if (i) { key += ", "; shown += ", "; }
        key += canonType(al->type, e);
        shown += canonType(al->type, e, 0, true);
    }
    if (isKind(target, Kind::Class) && as<ClassObj>(target)->name == "buffer" && as<ClassObj>(target)->flavor == ClassFlavor::Class && binds.size() == 1 && as<ClassObj>(target)->ctor) {
        auto b = makeObj<BuiltinObj>("buffer<" + shown + ">", [](Interp& I, Value self, Args& a) -> Value { return cudaMakeBuffer(I, as<StrObj>(self)->s, a); });
        b->data = mkStr(shown);
        return Value::obj(b);
    }
    // tensor<f32>(dane), tensor.rand<f32>(100)
    if (binds.size() == 1 && ((isKind(target, Kind::Class) && as<ClassObj>(target)->name == "tensor" && as<ClassObj>(target)->ctor) ||
                              (isKind(target, Kind::Builtin) && as<BuiltinObj>(target)->name.compare(0, 7, "tensor.") == 0)))
        return tensorSpecialize(*this, target, shown);
    struct { size_t n; size_t size() const { return n; } } targs{binds.size()};
    auto arityError = [&](const std::string& what, size_t want) {
        raise("TypeError", what + " oczekuje " + std::to_string(want) + (want == 1 ? " argumentu" : " argumentów") +
                           " typu, podano " + std::to_string(targs.size()));
    };
    if (isKind(target, Kind::Class)) {
        auto* c = as<ClassObj>(target);
        auto it = c->specs.find(key);
        if (it != c->specs.end()) return it->second;
        Ptr<ClassObj> spec;
        if (c->flavor == ClassFlavor::Builtin) {
            const char* cn = collectionName(c->name);
            if (!cn || std::string(cn) == "Tuple") raise("TypeError", "typ '" + c->name + "' nie jest generyczny");
            std::vector<int> params = std::string(cn) == "Dict" ? std::vector<int>{intern("K"), intern("V")} : std::vector<int>{intern("T")};
            if (targs.size() != params.size()) arityError(cn, params.size());
            spec = makeObj<ClassObj>(std::string(cn) + "<" + shown + ">");
            spec->flavor = ClassFlavor::Builtin;
            spec->ctor = typedCollectionCtor;
            for (size_t i = 0; i < params.size(); i++) spec->typeBindings.emplace_back(params[i], binds[i]);
        } else {
            if (c->genericBase) raise("TypeError", "typ '" + c->name + "' ma już podane argumenty typu");
            if (c->typeParams.empty()) raise("TypeError", "typ '" + c->name + "' nie jest generyczny");
            if (targs.size() != c->typeParams.size()) arityError(c->name, c->typeParams.size());
            for (size_t i = 0; i < targs.size(); i++)
                checkConstraint(c->name + "<" + key + ">", c->typeParams[i], c->typeConstraints[i], c->defEnv, binds[i]);
            spec = makeObj<ClassObj>(c->name + "<" + shown + ">");
            spec->flavor = c->flavor;
            spec->fields = c->fields;
            spec->defEnv = c->defEnv;
            spec->interfaceMethods = c->interfaceMethods;
            spec->variantArity = c->variantArity;
            spec->anyAccess = c->anyAccess;
            for (size_t i = 0; i < targs.size(); i++) spec->typeBindings.emplace_back(c->typeParams[i], binds[i]);
        }
        spec->genericBase = c;
        spec->bases.push_back(c);
        spec->baseRefs.push_back(target.o);
        spec->mro.push_back(spec.get());
        for (ClassObj* m : c->mro) spec->mro.push_back(m);
        Value sv = Value::obj(spec);
        c->specs[key] = sv;
        return sv;
    }
    if (isKind(target, Kind::Function)) {
        auto* f = as<FunctionObj>(target);
        FuncDecl* d = f->decl;
        if (d->typeParams.empty()) raise("TypeError", "funkcja '" + d->name + "' nie jest generyczna");
        if (targs.size() != d->typeParams.size()) arityError(d->name, d->typeParams.size());
        auto nf = makeObj<FunctionObj>(d, f->closure);
        nf->owner = f->owner;
        for (size_t i = 0; i < targs.size(); i++) {
            checkConstraint(d->name + "<" + key + ">", d->typeParams[i], d->typeConstraints[i], f->closure, binds[i]);
            nf->typeBindings.emplace_back(d->typeParams[i], binds[i]);
        }
        return Value::obj(nf);
    }
    if (isKind(target, Kind::BoundMethod)) {
        auto* bm = as<BoundMethodObj>(target);
        if (isKind(bm->fn, Kind::Function))
            return Value::obj(makeObj<BoundMethodObj>(bm->self, specializeBound(bm->fn, binds)));
    }
    // funkcje wbudowane (np. tensor.rand<f32>) — argumenty typu są w etapie 1 ignorowane
    return target;
}

// ---------------------------------------------------------------- wnioskowanie typów: maks(1, 2) -> T = int
static Ref classRefOf(Interp& I, const Value& sample, ClassObj* target) {
    if (isKind(sample, Kind::Instance)) {
        auto* inst = as<InstanceObj>(sample);
        // szukamy referencji do `target` w łańcuchu baz
        std::vector<std::pair<ClassObj*, Ref>> stack{{inst->cls, inst->clsRef}};
        while (!stack.empty()) {
            auto [c, r] = stack.back(); stack.pop_back();
            if (c == target) return r;
            for (size_t i = 0; i < c->bases.size() && i < c->baseRefs.size(); i++) stack.emplace_back(c->bases[i], c->baseRefs[i]);
        }
    }
    for (auto& r : I.classRefs) if (r.get() == target) return r;
    return nullptr;
}

static Value inferFrom(Interp& I, int param, const std::vector<Value>& samples) {
    std::vector<const Value*> vals;
    for (auto& v : samples) if (!v.isNone()) vals.push_back(&v);
    if (vals.empty()) return I.anyType();
    bool allNum = true, anyFloat = false, allBool = true;
    for (auto* v : vals) {
        if (!v->isNum()) allNum = false;
        if (v->isFloat()) anyFloat = true;
        if (!v->isBool()) allBool = false;
    }
    if (allNum && anyFloat && !allBool) {   // liczby zmiennoprzecinkowe: nazwa f64 (jak w deklaracjach)
        auto* t = new TypeNode();
        t->name = "f64";
        return Value::obj(makeObj<TypeAliasObj>("f64", t, I.builtins));
    }
    if (allNum) return I.aliasForClass(I.cls(allBool ? "bool" : "int"), nullptr);
    ClassObj* first = I.typeOf(*vals[0]);
    for (ClassObj* k : first->mro) {
        if (k->name == "object" && k->flavor == ClassFlavor::Builtin) break;
        bool all = true;
        for (auto* v : vals) if (!I.isInstance(*v, k)) { all = false; break; }
        if (all) return I.aliasForClass(k, classRefOf(I, *vals[0], k));
    }
    std::string types;
    for (auto* v : vals) { if (!types.empty()) types += ", "; types += I.typeName(*v); }
    I.raise("TypeError", "nie można wywnioskować typu " + nameOf(param) + " z argumentów typów: " + types +
                         " (podaj typ jawnie, np. f<" + I.typeName(*vals[0]) + ">(...))");
}

// Parametry typu funkcji generycznej: jawne (f<int>) albo wnioskowane z argumentów.
void Interp::bindFunctionTypes(FunctionObj* f, std::vector<Value>& pos, Args& a, const EnvRef& env) {
    FuncDecl* d = f->decl;
    for (auto& b : f->typeBindings) env->define(b.first, b.second);
    if (f->typeBindings.size() == d->typeParams.size()) return;
    // argument przypisany do każdego parametru (jak przy wiązaniu w callFunction)
    std::vector<const Value*> argFor(d->params.size(), nullptr);
    size_t pi = 0;
    for (size_t i = 0; i < d->params.size(); i++) {
        const Param& pr = d->params[i];
        if (pr.kind != ParamKind::Normal || pr.kwOnly) continue;
        if (pi < pos.size()) argFor[i] = &pos[pi++];
    }
    for (auto& kv : a.kw)
        for (size_t i = 0; i < d->params.size(); i++) if (d->params[i].name == kv.first) argFor[i] = &kv.second;
    for (size_t ti = 0; ti < d->typeParams.size(); ti++) {
        int T = d->typeParams[ti];
        bool bound = false;
        for (auto& b : f->typeBindings) if (b.first == T) bound = true;
        if (bound) continue;
        const std::string& tn = nameOf(T);
        std::vector<Value> samples;
        for (size_t i = 0; i < d->params.size(); i++) {
            TypeNode* pt = d->params[i].type;
            if (!pt || !argFor[i] || !pt->alts.empty()) continue;
            if (pt->name == tn && pt->args.empty()) samples.push_back(*argFor[i]);
            else if (collectionName(pt->name) && pt->args.size() == 1 && pt->args[0]->name == tn && pt->args[0]->args.empty() &&
                     isKind(*argFor[i], Kind::List)) {
                auto* l = as<ListObj>(*argFor[i]);
                if (l->elem && l->elem->canon != "any") {   // List<int> przekazana jako List<T>
                    samples.clear();
                    Value al = Value::obj(makeObj<TypeAliasObj>(l->elem->canon, l->elem->type, l->elem->env));
                    env->define(T, al);
                    goto next;
                }
                for (auto& x : l->items) samples.push_back(x);
            }
        }
        {
            Value b = inferFrom(*this, T, samples);
            checkConstraint(d->name, T, d->typeConstraints[ti], f->closure, b);
            env->define(T, b);
        }
    next:;
    }
}

// ---------------------------------------------------------------- wnioskowanie przy konstruktorze: Box(5) -> Box<int>
// Zwraca pustą wartość, gdy nie da się wywnioskować wszystkich parametrów (obiekt zostaje dynamiczny).
Value Interp::inferCtorTypes(ClassObj* c, const Ref& cref, Args& a) {
    static int initId = intern("__init__");
    const Value* ini = c->lookup(initId);
    std::vector<TypeNode*> ptypes;          // typ parametru dla kolejnych argumentów pozycyjnych
    std::vector<std::pair<int, TypeNode*>> named;
    if (ini && isKind(*ini, Kind::Function)) {
        auto* f = as<FunctionObj>(*ini);
        if (!f->overloads.empty()) return Value();
        for (size_t i = 1; i < f->decl->params.size(); i++) {
            const Param& p = f->decl->params[i];
            if (p.kind != ParamKind::Normal) break;
            if (!p.kwOnly) ptypes.push_back(p.type);
            named.emplace_back(p.name, p.type);
        }
    } else if (!ini) {
        for (auto& fi : c->fields) { ptypes.push_back(fi.type); named.emplace_back(fi.name, fi.type); }
    } else return Value();
    std::vector<Value> binds;
    for (size_t ti = 0; ti < c->typeParams.size(); ti++) {
        const std::string& tn = nameOf(c->typeParams[ti]);
        std::vector<Value> samples;
        auto take = [&](TypeNode* pt, const Value& v) {
            if (!pt || !pt->alts.empty()) return;
            if (pt->name == tn && pt->args.empty()) samples.push_back(v);
            else if (collectionName(pt->name) && pt->args.size() == 1 && pt->args[0]->name == tn && isKind(v, Kind::List))
                for (auto& x : as<ListObj>(v)->items) samples.push_back(x);
        };
        for (size_t i = 0; i < a.pos.size() && i < ptypes.size(); i++) take(ptypes[i], a.pos[i]);
        for (auto& kv : a.kw) for (auto& nt : named) if (nt.first == kv.first) take(nt.second, kv.second);
        Value b = inferFrom(*this, c->typeParams[ti], samples);
        if (bindingCanon(b) == "any") return Value();
        binds.push_back(b);
    }
    (void)cref;
    return specializeBound(Value::obj(cref), binds);
}

// ---------------------------------------------------------------- niejawne `this` (jak w C#)
// W metodzie i konstruktorze nazwa, która nie jest zmienną lokalną ani parametrem, jest najpierw
// szukana wśród pól i metod obiektu `this`, a dopiero potem w zasięgu modułu.
static Value* thisOf(Env* e) {
    static const int thisId = intern("this");
    if (!e->boundary || !e->fn || !e->fn->isMethod) return nullptr;
    Var* tv = e->find(thisId);
    if (!tv || !isKind(tv->v, Kind::Instance)) return nullptr;
    return &tv->v;
}

bool Interp::thisMember(Env* e, int name, Value& out) {
    Value* self = thisOf(e);
    if (!self) return false;
    auto* inst = as<InstanceObj>(*self);
    if (Value* f = inst->field(name)) {
        if (inst->cls->anyAccess) checkAccess(inst->cls, name, e->ownerClass);
        out = *f;
        return true;
    }
    if (const Value* m = inst->cls->lookup(name)) {
        if (inst->cls->anyAccess) checkAccess(inst->cls, name, e->ownerClass);
        if (isKind(*m, Kind::Property)) {   // właściwość: wywołanie get
            Args a;
            Value self2 = *self;
            out = callFunction(as<FunctionObj>(as<PropertyObj>(*m)->getter), a, &self2);
            return true;
        }
        if ((isKind(*m, Kind::Function) && as<FunctionObj>(*m)->decl->isMethod) || isKind(*m, Kind::Builtin))
            out = Value::obj(makeObj<BoundMethodObj>(*self, *m));
        else out = *m;
        return true;
    }
    if (Value* b = backing(*self)) {   // class X(list): metody typu wbudowanego bez this.
        NativeFn fn;
        if (builtinMethod(*b, name, fn)) {
            auto bf = makeObj<BuiltinObj>(nameOf(name), fn);
            out = Value::obj(makeObj<BoundMethodObj>(*b, Value::obj(bf)));
            return true;
        }
    }
    return false;
}

// Składowa klasy pobrana przez specjalizację (Box<int>.utworz, Wynik<f64, str>.Ok):
// funkcje statyczne i warianty enum widzą powiązania parametrów typu.
Value Interp::classMember(ClassObj* c, const Value& m) {
    if (!c->genericBase || c->flavor == ClassFlavor::Builtin || c->typeBindings.empty()) return m;
    if (isKind(m, Kind::Function)) {
        auto* f = as<FunctionObj>(m);
        if (f->decl->isMethod) return m;
        std::string key = "#fun:" + std::to_string((uintptr_t)f);
        auto it = c->specs.find(key);
        if (it != c->specs.end()) return it->second;
        EnvRef e = newEnv(f->closure, false);
        for (auto& b : classBindings(c)) e->define(b.first, b.second);
        auto nf = makeObj<FunctionObj>(f->decl, e);
        nf->owner = f->owner;
        nf->typeBindings = f->typeBindings;
        for (auto& ov : f->overloads) {
            auto* of = as<FunctionObj>(ov);
            auto g = makeObj<FunctionObj>(of->decl, e);
            g->owner = of->owner;
            nf->overloads.push_back(Value::obj(g));
        }
        Value v = Value::obj(nf);
        c->specs[key] = v;
        return v;
    }
    if (isKind(m, Kind::Class)) {
        auto* vc = as<ClassObj>(m);
        if (vc->flavor != ClassFlavor::Variant || vc->enumOwner != c->genericBase) return m;
        std::string key = "#variant:" + vc->name;
        auto it = c->specs.find(key);
        if (it != c->specs.end()) return it->second;
        auto sv = makeObj<ClassObj>(vc->name);
        sv->flavor = ClassFlavor::Variant;
        sv->variantArity = vc->variantArity;
        sv->enumOwner = vc->enumOwner;
        sv->fields = vc->fields;
        sv->defEnv = classTypeEnv(c);
        sv->genericBase = nullptr;
        sv->bases.push_back(vc);
        sv->baseRefs.push_back(m.o);
        sv->mro.push_back(sv.get());
        sv->mro.push_back(c);
        for (ClassObj* k : vc->mro) if (std::find(sv->mro.begin(), sv->mro.end(), k) == sv->mro.end()) sv->mro.push_back(k);
        Value v = Value::obj(sv);
        c->specs[key] = v;
        return v;
    }
    return m;
}

void Interp::warn(const std::string& msg) {
    std::string key = std::string(curFile ? *curFile : "") + ":" + std::to_string(curLine) + ":" + msg;
    if (!warned.insert(key).second) return;
    std::string out = std::string(curFile ? *curFile : "<stdin>") + ":" + std::to_string(curLine) + ": " +
                      tr("ostrzeżenie") + ": " + tr(msg) + "\n";
    std::fflush(stdout);
    std::fwrite(out.data(), 1, out.size(), stderr);
    std::fflush(stderr);
}

static size_t editDistance(const std::string& a, const std::string& b) {
    std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); j++) prev[j] = j;
    for (size_t i = 1; i <= a.size(); i++) {
        cur[0] = i;
        for (size_t j = 1; j <= b.size(); j++)
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1)});
        std::swap(prev, cur);
    }
    return prev[b.size()];
}

// Przypisanie w metodzie do nazwy, która nie jest polem, tworzy zmienną lokalną (jak w Pythonie).
// Jeśli nazwa jest bardzo podobna do istniejącego pola, to prawie na pewno literówka — ostrzegamy.
void Interp::warnFieldTypo(Env* e, int name) {
    Value* self = thisOf(e);
    if (!self) return;
    auto* inst = as<InstanceObj>(*self);
    const std::string& n = nameOf(name);
    if (n.size() < 3 || n[0] == '_') return;
    std::vector<int> names;
    for (auto& f : inst->fields) names.push_back(f.first);
    for (auto& f : inst->cls->fields) names.push_back(f.name);
    for (int fid : names) {
        const std::string& fn = nameOf(fid);
        if (fn == n || fn.size() < 3) continue;
        size_t d = editDistance(n, fn);
        if (d <= (fn.size() >= 6 ? 2u : 1u)) {
            warn("przypisanie do '" + n + "' tworzy zmienną lokalną metody, a obiekt ma pole '" + fn +
                 "' — literówka? (pole: '" + fn + " = ...' lub 'this." + fn + " = ...')");
            return;
        }
    }
}

bool Interp::assignThisField(Env* e, int name, const Value& v) {
    Value* self = thisOf(e);
    if (!self) return false;
    auto* inst = as<InstanceObj>(*self);
    bool known = inst->field(name) != nullptr;
    if (!known) for (auto& f : inst->cls->fields) if (f.name == name) { known = true; break; }
    if (!known) {   // właściwość albo pole statyczne klasy
        if (const Value* m = inst->cls->lookup(name)) {
            if (isKind(*m, Kind::Property)) known = true;
            else for (ClassObj* k : inst->cls->mro) if (k->staticNames.count(name)) { known = true; break; }
        }
    }
    if (!known) return false;
    Value self2 = *self;   // setAttr może wywołać setter, który nadpisze zmienne środowiska
    setAttr(self2, name, v);
    return true;
}

// ======================================================================= modyfikatory dostępu
// Klasa, w której kodzie jesteśmy: właściciel bieżącej metody / funkcji statycznej, a dla lambd
// i funkcji zagnieżdżonych — leksykalnie otaczająca metoda.
ClassObj* Interp::currentClass() {
    if (frames.empty()) return nullptr;
    FunctionObj* f = frames.back().fn;
    if (!f) return nullptr;
    if (f->owner) return f->owner;
    for (Env* e = f->closure.get(); e; e = e->parent.get()) {
        if (e->ownerClass) return e->ownerClass;
        if (e->classBody) return e->classBody;
    }
    return nullptr;
}

bool Interp::accessOk(ClassObj* c, int name, ClassObj* from) {
    // pamięć podręczna (klasa, nazwa, klasa wywołująca); modyfikatory ustala definicja klasy, która zmienia wersję
    struct Entry { ClassObj* c = nullptr; ClassObj* from = nullptr; int name = -1; uint32_t version = 0; bool ok = false; };
    static Entry cache[512];
    Entry& en = cache[(((uintptr_t)c >> 4) ^ ((uintptr_t)from >> 7) ^ (uintptr_t)name * 31) & 511];
    if (en.c == c && en.from == from && en.name == name && en.version == g_classVersion) return en.ok;
    bool ok = true;
    ClassObj* f = from;
    for (ClassObj* k : c->mro) {
        auto it = k->memberAccess.find(name);
        if (it == k->memberAccess.end()) continue;
        if (f && f->genericBase) f = f->genericBase;
        ok = it->second == 2 ? f == k : f && (f == k || f->isSubclassOf(k));
        break;
    }
    en = Entry{c, from, name, g_classVersion, ok};
    return ok;
}
void Interp::checkAccess(ClassObj* c, int name, ClassObj* from) {
    if (accessOk(c, name, from)) return;
    for (ClassObj* k : c->mro) {
        auto it = k->memberAccess.find(name);
        if (it == k->memberAccess.end()) continue;
        ClassObj* decl = k;
        if (from && from->genericBase) from = from->genericBase;
        if (it->second == 2) {
            if (from == decl) return;
            raise("AttributeError", "'" + nameOf(name) + "' jest prywatne (private) w klasie " + decl->name);
        }
        if (from && (from == decl || from->isSubclassOf(decl))) return;
        raise("AttributeError", "'" + nameOf(name) + "' jest chronione (protected) w klasie " + decl->name +
                                " — dostępne tylko w niej i w klasach pochodnych");
    }
}

// Czy wykonuje się konstruktor tej klasy (albo bazowej, przez super().con) — dla pól readonly.
bool Interp::isCtorContext(ClassObj* cls) {
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
        FunctionObj* f = it->fn;
        if (!f) continue;
        if (!f->decl->isCtor) return false;
        if (!isKind(it->self, Kind::Instance)) return false;
        ClassObj* sc = as<InstanceObj>(it->self)->cls;
        return sc == cls || sc->isSubclassOf(cls) || cls->isSubclassOf(sc);
    }
    return false;
}

bool Interp::setStatic(ClassObj* c, int name, const Value& v) {
    for (ClassObj* k : c->mro) {
        if (k->staticNames.count(name)) { k->attrs[name] = v; return true; }
    }
    return false;
}

} // namespace ax
