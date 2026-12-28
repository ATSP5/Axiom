// Axiom — refleksja (moduł `reflect`): pola, metody, sygnatury funkcji, atrybuty, parametry typów.
//
//   import reflect;
//   for p in reflect.fields(Osoba) { print(p.name, p.type, p.readonly, p.attributes); }
//   reflect.signature(f).params[0].name;   reflect.get_attribute(Osoba, Tabela).nazwa;
#include "interp.h"
#include "native.h"
#include <algorithm>
#include <set>

namespace ax {

using namespace nat;

namespace {

std::string typeText(TypeNode* t) {
    if (!t) return "";
    if (!t->alts.empty()) {
        std::string s;
        for (size_t i = 0; i < t->alts.size(); i++) { if (i) s += " | "; s += typeText(t->alts[i]); }
        return s;
    }
    std::string s = t->name;
    if (!t->args.empty()) {
        s += "<";
        for (size_t i = 0; i < t->args.size(); i++) { if (i) s += ", "; s += typeText(t->args[i]); }
        s += ">";
    }
    if (t->optional) s += "?";
    return s;
}

Value named(std::initializer_list<std::pair<const char*, Value>> items) {
    auto t = makeObj<TupleObj>();
    for (auto& [n, v] : items) { t->items.push_back(v); t->names.push_back(intern(n)); }
    return Value::obj(t);
}

ClassObj* classOf(Interp& I, const Value& x, const char* fn) {
    if (isKind(x, Kind::Class)) return as<ClassObj>(x);
    if (isKind(x, Kind::Instance)) return as<InstanceObj>(x)->cls;
    I.raise("TypeError", std::string("reflect.") + fn + "(): oczekiwano klasy albo obiektu, nie '" + I.typeName(x) + "'");
}
FunctionObj* funcOf(const Value& x) {
    if (isKind(x, Kind::Function)) return as<FunctionObj>(x);
    if (isKind(x, Kind::BoundMethod)) {
        const Value& f = as<BoundMethodObj>(x)->fn;
        if (isKind(f, Kind::Function)) return as<FunctionObj>(f);
    }
    return nullptr;
}

Value evalDefault(Interp& I, Node* d, const EnvRef& env) {
    if (!d) return Value();
    try { return I.eval(d, env ? env : I.builtins); } catch (AxThrow&) { return Value(); }
}

// reflect.fields(klasa | obiekt) -> [(name, type, readonly, default, has_default, attributes, owner)]
Value rFields(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "fields");
    ClassObj* c = classOf(I, a.pos[0], "fields");
    std::vector<Value> out;
    std::set<int> seen;
    for (auto it = c->mro.rbegin(); it != c->mro.rend(); ++it) {   // najpierw pola klas bazowych
        ClassObj* k = *it;
        for (auto& f : k->fields) {
            if (!seen.insert(f.name).second) continue;
            out.push_back(named({{"name", mkStr(nameOf(f.name))}, {"type", mkStr(typeText(f.type))}, {"readonly", Value::boolean(f.readonly)},
                                 {"default", evalDefault(I, f.deflt, k->defEnv)}, {"has_default", Value::boolean(f.deflt != nullptr)},
                                 {"attributes", mkList(f.attributes)}, {"owner", mkStr(k->name)}}));
        }
    }
    return mkList(out);
}

Value paramsOf(Interp& I, FunctionObj* f, bool skipThis) {
    std::vector<Value> ps;
    FuncDecl* d = f->decl;
    for (size_t i = 0; i < d->params.size(); i++) {
        const Param& p = d->params[i];
        if (skipThis && i == 0 && d->isMethod) continue;
        const char* kind = p.kind == ParamKind::Star ? "*args" : p.kind == ParamKind::DStar ? "**kwargs" : p.kwOnly ? "keyword" : "positional";
        ps.push_back(named({{"name", mkStr(nameOf(p.name))}, {"type", mkStr(typeText(p.type))}, {"default", evalDefault(I, p.deflt, f->closure)},
                            {"has_default", Value::boolean(p.deflt != nullptr)}, {"kind", mkStr(kind)},
                            {"mode", mkStr(p.mode == ParamMode::Mut ? "mut" : p.mode == ParamMode::Move ? "move" : "")}}));
    }
    return mkList(ps);
}

// reflect.signature(f) -> (name, params, returns, is_async, is_method, type_params, text, needs)
Value rSignature(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "signature");
    FunctionObj* f = funcOf(a.pos[0]);
    if (!f) {
        if (isKind(a.pos[0], Kind::Builtin))
            return named({{"name", mkStr(as<BuiltinObj>(a.pos[0])->name)}, {"params", mkList()}, {"returns", mkStr("")}, {"is_async", Value::boolean(false)},
                          {"is_method", Value::boolean(false)}, {"type_params", mkList()}, {"text", mkStr(as<BuiltinObj>(a.pos[0])->name + "(...)")}, {"needs", mkList()}});
        I.raise("TypeError", "reflect.signature(): oczekiwano funkcji albo metody, nie '" + I.typeName(a.pos[0]) + "'");
    }
    FuncDecl* d = f->decl;
    Value params = paramsOf(I, f, true);
    std::string text = d->name + "(";
    bool first = true;
    for (auto& p : as<ListObj>(params)->items) {
        auto* t = as<TupleObj>(p);
        if (!first) text += ", ";
        first = false;
        std::string kind = as<StrObj>(t->items[4])->s;
        if (const std::string& mode = as<StrObj>(t->items[5])->s; !mode.empty()) text += mode + " ";
        text += (kind == "*args" ? "*" : kind == "**kwargs" ? "**" : "") + as<StrObj>(t->items[0])->s;
        if (!as<StrObj>(t->items[1])->s.empty()) text += ": " + as<StrObj>(t->items[1])->s;
        if (I.truthy(t->items[3])) text += " = " + I.repr(t->items[2]);
    }
    text += ")";
    std::string ret = typeText(d->ret);
    if (!ret.empty()) text += " -> " + ret;
    std::vector<Value> needs;
    for (int bit = 0; bit < 6; bit++) if (d->needs != NEED_ALL && (d->needs >> bit & 1)) needs.push_back(mkStr(needNames((uint8_t)(1 << bit))));
    if (!needs.empty()) text += " needs " + needNames(d->needs);
    std::vector<Value> tps;
    for (int tp : d->typeParams) tps.push_back(mkStr(nameOf(tp)));
    return named({{"name", mkStr(d->name)}, {"params", params}, {"returns", mkStr(ret)}, {"is_async", Value::boolean(d->isAsync)},
                  {"is_method", Value::boolean(d->isMethod)}, {"type_params", mkList(tps)}, {"text", mkStr(text)}, {"needs", mkList(needs)}});
}

// reflect.methods(klasa | obiekt, special = false) -> posortowane nazwy metod (z klasami bazowymi)
Value rMethods(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "methods");
    ClassObj* c = classOf(I, a.pos[0], "methods");
    bool special = I.truthy(argOrKw(a, 1, "special", Value::boolean(false)));
    std::set<std::string> names;
    for (ClassObj* k : c->mro) {
        if (k->flavor == ClassFlavor::Builtin) continue;
        for (auto& [id, v] : k->attrs) {
            bool method = (isKind(v, Kind::Function) && as<FunctionObj>(v)->decl->isMethod) || isKind(v, Kind::Builtin);
            if (!method) continue;
            std::string n = nameOf(id);
            if (!special && n.size() > 1 && n[0] == '_' && n[1] == '_') continue;
            names.insert(n);
        }
    }
    std::vector<Value> out;
    for (auto& n : names) out.push_back(mkStr(n));
    return mkList(out);
}

std::vector<Value> attrsOf(Interp& I, const Value& x, const Value& member) {
    std::vector<Value> out;
    if (!member.isNone()) {   // atrybuty pola / metody: reflect.attributes(Klasa, "pole")
        ClassObj* c = classOf(I, x, "attributes");
        int id = intern(I.str(member));
        for (ClassObj* k : c->mro) {
            for (auto& f : k->fields) if (f.name == id) return f.attributes;
            auto it = k->attrs.find(id);
            if (it != k->attrs.end() && isKind(it->second, Kind::Function)) return as<FunctionObj>(it->second)->attributes;
        }
        I.raise("AttributeError", "reflect.attributes(): typ '" + c->name + "' nie ma składowej '" + I.str(member) + "'");
    }
    if (FunctionObj* f = funcOf(x)) return f->attributes;
    if (isKind(x, Kind::Class) || isKind(x, Kind::Instance)) {
        ClassObj* c = classOf(I, x, "attributes");
        for (ClassObj* k : c->mro) out.insert(out.end(), k->attributes.begin(), k->attributes.end());   // także dziedziczone
        return out;
    }
    return out;
}
bool matches(Interp& I, const Value& at, const Value& typ) {
    if (typ.isNone()) return true;
    Args b;
    b.pos.push_back(at);
    b.pos.push_back(typ);
    Value isi = I.builtins->find(intern("isinstance"))->v;
    return I.truthy(I.call(isi, b));
}

// reflect.attributes(x, typ = none, member = none)
Value rAttributes(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 3, "attributes");
    Value typ = argOrKw(a, 1, "type"), member = argOrKw(a, 2, "member");
    std::vector<Value> out;
    for (auto& at : attrsOf(I, a.pos[0], member)) if (matches(I, at, typ)) out.push_back(at);
    return mkList(out);
}
Value rGetAttribute(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "get_attribute");
    for (auto& at : attrsOf(I, a.pos[0], argOrKw(a, 2, "member"))) if (matches(I, at, a.pos[1])) return at;
    return Value();
}
Value rHasAttribute(Interp& I, Value self, Args& a) { return Value::boolean(!rGetAttribute(I, self, a).isNone()); }

// reflect.type_args(obiekt | klasa) -> {"T": int, ...}
Value rTypeArgs(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "type_args");
    ClassObj* c = classOf(I, a.pos[0], "type_args");
    Value d = mkDict();
    for (auto& [name, v] : I.classBindings(c)) as<DictObj>(d)->set(mkStr(nameOf(name)), v);
    return d;
}
Value rMro(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "mro");
    ClassObj* c = classOf(I, a.pos[0], "mro");
    std::vector<Value> out;
    for (ClassObj* k : c->mro) {
        bool found = false;
        for (auto& r : I.classRefs) if (r.get() == k) { out.push_back(Value::obj(r)); found = true; break; }
        if (!found) out.push_back(mkStr(k->name));
    }
    return mkList(out);
}
Value rIsMethod(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "is_method");
    FunctionObj* f = funcOf(a.pos[0]);
    return Value::boolean(isKind(a.pos[0], Kind::BoundMethod) || (f && f->decl->isMethod));
}

} // namespace

Value reflectModule(Interp& I) {
    (void)I;
    return module("reflect", {{"fields", fn("fields", rFields)}, {"methods", fn("methods", rMethods)}, {"signature", fn("signature", rSignature)},
                              {"attributes", fn("attributes", rAttributes)}, {"get_attribute", fn("get_attribute", rGetAttribute)},
                              {"has_attribute", fn("has_attribute", rHasAttribute)}, {"type_args", fn("type_args", rTypeArgs)},
                              {"mro", fn("mro", rMro)}, {"is_method", fn("is_method", rIsMethod)}});
}

} // namespace ax
