// Axiom — pomocnicze funkcje dla modułów natywnych (klasy, moduły, argumenty).
#pragma once
#include "interp.h"

namespace ax::nat {

inline Value module(const std::string& name, std::vector<std::pair<const char*, Value>> items) {
    auto m = std::make_shared<ModuleObj>(name);
    for (auto& p : items) m->natives[intern(p.first)] = p.second;
    return Value::obj(m);
}
inline Value fn(const char* n, NativeFn f) { return mkBuiltin(n, f); }

inline Value kw(const Args& a, const char* name, Value d = Value()) {
    if (const Value* v = a.getKw(intern(name))) return *v;
    return d;
}
inline Value argOrKw(const Args& a, size_t i, const char* name, Value d = Value()) {
    if (a.pos.size() > i) return a.pos[i];
    return kw(a, name, d);
}

inline ClassObj* nativeClass(Interp& I, const char* name, NativeFn ctor, std::initializer_list<std::pair<const char*, NativeFn>> methods,
                             const char* base = "object") {
    auto c = std::make_shared<ClassObj>(name);
    c->flavor = ClassFlavor::Class;
    c->ctor = ctor;
    c->mro.push_back(c.get());
    ClassObj* b = I.cls(base);
    c->bases.push_back(b);
    for (ClassObj* x : b->mro) c->mro.push_back(x);
    for (auto& m : methods) c->attrs[intern(m.first)] = mkBuiltin(m.first, m.second);
    I.classRefs.push_back(c);
    return c.get();
}
inline Ref refOf(Interp& I, ClassObj* c) {
    for (auto it = I.classRefs.rbegin(); it != I.classRefs.rend(); ++it) if (it->get() == c) return *it;
    return nullptr;
}
inline Value classVal(Interp& I, ClassObj* c) { return Value::obj(refOf(I, c)); }
inline Value newInst(Interp& I, ClassObj* c) {
    auto i = std::make_shared<InstanceObj>(c, refOf(I, c));
    i->fields.reserve(24);   // wskaźniki do pól natywnych pozostają ważne
    return Value::obj(i);
}
inline Value& F(const Value& inst, const char* name) {
    auto* i = as<InstanceObj>(inst);
    int id = intern(name);
    if (!i->field(id)) i->setField(id, Value());
    return *i->field(id);
}
inline std::string strOf(Interp& I, const Value& v) { return isKind(v, Kind::Str) ? as<StrObj>(v)->s : I.str(v); }
inline const std::string& dataOf(Interp& I, const Value& v, const char* fnName) {
    if (isKind(v, Kind::Bytes)) return as<BytesObj>(v)->data;
    if (isKind(v, Kind::Str)) return as<StrObj>(v)->s;
    I.raise("TypeError", std::string(fnName) + "(): oczekiwano bytes lub str, nie '" + I.typeName(v) + "'");
}
inline Value mkSet(Interp&, const std::vector<Value>& items = {}) {
    auto s = std::make_shared<SetObj>();
    for (auto& v : items) s->d.set(v, Value());
    return Value::obj(s);
}

} // namespace ax::nat
