// Axiom — biblioteka standardowa (moduły natywne): json, re, datetime, os / os.path, shutil, glob,
// base64, hashlib, uuid, statistics, csv, subprocess, itertools, functools.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "interp.h"
#include "tznames.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <regex>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/wait.h>
extern char** environ;
#endif

namespace ax {

namespace fs = std::filesystem;

bool readAllFileForStdlib(const std::string& path, std::string& out);

namespace {

int N(const char* s) { return intern(s); }

Value module(const std::string& name, std::vector<std::pair<const char*, Value>> items) {
    auto m = makeObj<ModuleObj>(name);
    for (auto& p : items) m->natives[intern(p.first)] = p.second;
    return Value::obj(m);
}
Value fn(const char* n, NativeFn f) { return mkBuiltin(n, f); }

fs::path P(const std::string& s) { return fs::u8path(s); }
std::string S(const fs::path& p) {
    auto u = p.u8string();
    std::string s(u.begin(), u.end());
    return s;
}

Value kw(const Args& a, const char* name, Value d = Value()) {
    if (const Value* v = a.getKw(intern(name))) return *v;
    return d;
}
Value argOrKw(const Args& a, size_t i, const char* name, Value d = Value()) {
    if (a.pos.size() > i) return a.pos[i];
    return kw(a, name, d);
}

// ---------------------------------------------------------------- klasy natywne
ClassObj* nativeClass(Interp& I, const char* name, NativeFn ctor, std::initializer_list<std::pair<const char*, NativeFn>> methods) {
    auto c = makeObj<ClassObj>(name);
    c->flavor = ClassFlavor::Class;
    c->ctor = ctor;
    c->mro.push_back(c.get());
    ClassObj* obj = I.cls("object");
    c->bases.push_back(obj);
    c->mro.push_back(obj);
    for (auto& m : methods) c->attrs[intern(m.first)] = mkBuiltin(m.first, m.second);
    I.classRefs.push_back(c);
    return c.get();
}
Ref refOf(Interp& I, ClassObj* c) {
    for (auto& r : I.classRefs) if (r.get() == c) return r;
    return nullptr;
}
Value classVal(Interp& I, ClassObj* c) { return Value::obj(refOf(I, c)); }
Value newInst(Interp& I, ClassObj* c) { return Value::obj(makeObj<InstanceObj>(c, refOf(I, c))); }
Value& F(const Value& inst, const char* name) {
    auto* i = as<InstanceObj>(inst);
    int id = intern(name);
    if (!i->field(id)) i->setField(id, Value());
    return *i->field(id);
}
std::string strOf(Interp& I, const Value& v) { return isKind(v, Kind::Str) ? as<StrObj>(v)->s : I.str(v); }
const std::string& dataOf(Interp& I, const Value& v, const char* fnName) {
    if (isKind(v, Kind::Bytes)) return as<BytesObj>(v)->data;
    if (isKind(v, Kind::Str)) return as<StrObj>(v)->s;
    I.raise("TypeError", std::string(fnName) + "(): oczekiwano bytes lub str, nie '" + I.typeName(v) + "'");
}

// ======================================================================= json
struct JsonIn {
    Interp& I;
    const std::string& s;
    size_t i = 0;
    [[noreturn]] void err(const std::string& m) { I.raise("ValueError", "JSON: " + m + " (pozycja " + std::to_string(i) + ")"); }
    void ws() { while (i < s.size() && std::isspace((unsigned char)s[i])) i++; }
    Value value(int depth) {
        if (depth > 500) err("zbyt głębokie zagnieżdżenie");
        ws();
        if (i >= s.size()) err("nieoczekiwany koniec danych");
        char c = s[i];
        if (c == '{') {
            i++;
            Value d = mkDict();
            ws();
            if (i < s.size() && s[i] == '}') { i++; return d; }
            for (;;) {
                ws();
                if (i >= s.size() || s[i] != '"') err("oczekiwano klucza w cudzysłowie");
                Value k = mkStr(str());
                ws();
                if (i >= s.size() || s[i] != ':') err("oczekiwano ':'");
                i++;
                Value v = value(depth + 1);
                as<DictObj>(d)->set(k, v);
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == '}') { i++; return d; }
                err("oczekiwano ',' lub '}'");
            }
        }
        if (c == '[') {
            i++;
            std::vector<Value> items;
            ws();
            if (i < s.size() && s[i] == ']') { i++; return mkList(items); }
            for (;;) {
                items.push_back(value(depth + 1));
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == ']') { i++; return mkList(items); }
                err("oczekiwano ',' lub ']'");
            }
        }
        if (c == '"') return mkStr(str());
        if (s.compare(i, 4, "true") == 0) { i += 4; return Value::boolean(true); }
        if (s.compare(i, 5, "false") == 0) { i += 5; return Value::boolean(false); }
        if (s.compare(i, 4, "null") == 0) { i += 4; return Value(); }
        if (s.compare(i, 3, "NaN") == 0) { i += 3; return Value::flt(NAN); }
        if (s.compare(i, 8, "Infinity") == 0) { i += 8; return Value::flt(INFINITY); }
        if (s.compare(i, 9, "-Infinity") == 0) { i += 9; return Value::flt(-INFINITY); }
        if (c == '-' || std::isdigit((unsigned char)c)) {
            size_t st = i;
            bool flt = false;
            if (s[i] == '-') i++;
            while (i < s.size() && std::isdigit((unsigned char)s[i])) i++;
            if (i < s.size() && s[i] == '.') { flt = true; i++; while (i < s.size() && std::isdigit((unsigned char)s[i])) i++; }
            if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
                flt = true;
                i++;
                if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
                while (i < s.size() && std::isdigit((unsigned char)s[i])) i++;
            }
            std::string num = s.substr(st, i - st);
            if (!flt) {
                errno = 0;
                long long v = std::strtoll(num.c_str(), nullptr, 10);
                if (errno != ERANGE) return Value::integer(v);
            }
            return Value::flt(std::strtod(num.c_str(), nullptr));
        }
        err(std::string("nieoczekiwany znak '") + c + "'");
    }
    std::string str() {
        std::string out;
        i++;
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if ((unsigned char)c < 0x20) err("znak sterujący w tekście");
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) err("niezamknięty tekst");
            char e = s[i++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    if (i + 4 > s.size()) err("niepełna sekwencja \\u");
                    uint32_t cp = (uint32_t)std::strtoul(s.substr(i, 4).c_str(), nullptr, 16);
                    i += 4;
                    if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        uint32_t lo = (uint32_t)std::strtoul(s.substr(i + 2, 4).c_str(), nullptr, 16);
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        i += 6;
                    }
                    utf8Append(out, cp);
                    break;
                }
                default: err(std::string("niepoprawna sekwencja \\") + e);
            }
        }
        if (i >= s.size()) err("niezamknięty tekst");
        i++;
        return out;
    }
};

struct JsonOut {
    Interp& I;
    int indent = -1;
    bool sortKeys = false, ensureAscii = false;
    Value deflt;
    std::string sep = ", ", kvsep = ": ";
    void str(std::string& o, const std::string& s) {
        o += '"';
        for (uint32_t cp : utf8Decode(s)) {
            switch (cp) {
                case '"': o += "\\\""; break;
                case '\\': o += "\\\\"; break;
                case '\n': o += "\\n"; break;
                case '\r': o += "\\r"; break;
                case '\t': o += "\\t"; break;
                case '\b': o += "\\b"; break;
                case '\f': o += "\\f"; break;
                default:
                    if (cp < 0x20 || (ensureAscii && cp > 0x7E)) {
                        char b[16];
                        if (cp >= 0x10000) {
                            uint32_t v = cp - 0x10000;
                            std::snprintf(b, sizeof b, "\\u%04x\\u%04x", 0xD800 + (v >> 10), 0xDC00 + (v & 0x3FF));
                        } else std::snprintf(b, sizeof b, "\\u%04x", cp);
                        o += b;
                    } else utf8Append(o, cp);
            }
        }
        o += '"';
    }
    void nl(std::string& o, int depth) {
        if (indent < 0) return;
        o += '\n';
        o.append((size_t)(indent * depth), ' ');
    }
    void value(std::string& o, const Value& v, int depth) {
        if (depth > 500) I.raise("ValueError", "JSON: zbyt głębokie zagnieżdżenie (cykl?)");
        if (v.isNone()) { o += "null"; return; }
        if (v.isBool()) { o += v.b ? "true" : "false"; return; }
        if (v.isInt()) { o += std::to_string(v.i); return; }
        if (v.isFloat()) {
            if (std::isnan(v.f)) o += "NaN";
            else if (std::isinf(v.f)) o += v.f > 0 ? "Infinity" : "-Infinity";
            else o += fmtFloat(v.f);
            return;
        }
        if (isKind(v, Kind::Str)) { str(o, as<StrObj>(v)->s); return; }
        if (isKind(v, Kind::List) || isKind(v, Kind::Tuple) || isKind(v, Kind::Set) || isKind(v, Kind::Range)) {
            auto items = I.toVector(v);
            o += '[';
            for (size_t k = 0; k < items.size(); k++) {
                if (k) o += indent >= 0 ? "," : sep;
                nl(o, depth + 1);
                value(o, items[k], depth + 1);
            }
            if (!items.empty()) nl(o, depth);
            o += ']';
            return;
        }
        if (isKind(v, Kind::Dict) || isKind(v, Kind::Instance)) {
            std::vector<std::pair<std::string, Value>> kv;
            if (isKind(v, Kind::Dict)) {
                as<DictObj>(v)->each([&](const Value& k, const Value& x) {
                    std::string ks;
                    if (isKind(k, Kind::Str)) ks = as<StrObj>(k)->s;
                    else if (k.isNum() || k.isNone()) ks = k.isNone() ? "null" : k.isBool() ? (k.b ? "true" : "false") : I.str(k);
                    else I.raise("TypeError", "JSON: klucze muszą być tekstami lub liczbami, nie '" + I.typeName(k) + "'");
                    kv.emplace_back(ks, x);
                });
            } else {
                auto* inst = as<InstanceObj>(v);
                if (!deflt.isNone()) { value(o, I.call1(deflt, v), depth); return; }
                if (inst->cls->flavor == ClassFlavor::Enum) { value(o, *inst->field(intern("value")), depth); return; }
                for (auto& f : inst->fields) if (nameOf(f.first)[0] != '_') kv.emplace_back(nameOf(f.first), f.second);
            }
            if (sortKeys) std::stable_sort(kv.begin(), kv.end(), [](auto& a, auto& b) { return a.first < b.first; });
            o += '{';
            for (size_t k = 0; k < kv.size(); k++) {
                if (k) o += indent >= 0 ? "," : sep;
                nl(o, depth + 1);
                str(o, kv[k].first);
                o += kvsep;
                value(o, kv[k].second, depth + 1);
            }
            if (!kv.empty()) nl(o, depth);
            o += '}';
            return;
        }
        if (!deflt.isNone()) { value(o, I.call1(deflt, v), depth); return; }
        I.raise("TypeError", "JSON: obiekt typu '" + I.typeName(v) + "' nie jest serializowalny");
    }
};

std::string jsonDumps(Interp& I, const Value& v, const Args& a) {
    JsonOut out{I};
    Value ind = kw(a, "indent");
    if (ind.isInt()) out.indent = (int)ind.i;
    out.sortKeys = I.truthy(kw(a, "sort_keys", Value::boolean(false)));
    out.ensureAscii = I.truthy(kw(a, "ensure_ascii", Value::boolean(false)));
    out.deflt = kw(a, "default");
    if (out.indent >= 0) out.sep = ",";
    std::string o;
    out.value(o, v, 0);
    return o;
}
Value jsonDumpsFn(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "dumps"); return mkStr(jsonDumps(I, a.pos[0], a)); }
Value jsonLoadsFn(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "loads");
    std::string s = dataOf(I, a.pos[0], "loads");
    JsonIn in{I, s};
    Value v = in.value(0);
    in.ws();
    if (in.i != s.size()) in.err("nadmiarowe dane po wartości");
    return v;
}
Value jsonDumpFn(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "dump");
    Args w;
    w.pos.push_back(mkStr(jsonDumps(I, a.pos[0], a)));
    return I.callMethod(a.pos[1], N("write"), w);
}
Value jsonLoadFn(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "load");
    Args r;
    Value text = I.callMethod(a.pos[0], N("read"), r);
    Args l;
    l.pos.push_back(text);
    return jsonLoadsFn(I, Value(), l);
}

// ======================================================================= re
struct Compiled {
    std::regex rx;
    std::vector<std::string> names;   // nazwy grup (indeks = numer grupy - 1)
    std::string pattern;
    int flags = 0;
    size_t groups = 0;
};
enum { RE_I = 2, RE_M = 8, RE_S = 16, RE_X = 64 };

std::shared_ptr<Compiled> compileRe(Interp& I, const std::string& pat, int flags) {
    static std::map<std::pair<std::string, int>, std::shared_ptr<Compiled>> cache;
    auto key = std::make_pair(pat, flags);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    auto c = std::make_shared<Compiled>();
    c->pattern = pat;
    std::string p = pat, o;
    // flagi wbudowane na początku: (?i) (?m) (?s) (?x)
    while (p.size() >= 4 && p.compare(0, 2, "(?") == 0 && std::strchr("imsx", p[2]) && p.find(')') != std::string::npos) {
        size_t e = p.find(')');
        std::string fl = p.substr(2, e - 2);
        if (fl.find_first_not_of("imsx") != std::string::npos) break;
        for (char f : fl) flags |= f == 'i' ? RE_I : f == 'm' ? RE_M : f == 's' ? RE_S : RE_X;
        p = p.substr(e + 1);
    }
    c->flags = flags;
    bool inClass = false;
    for (size_t i = 0; i < p.size(); i++) {
        char ch = p[i];
        if (ch == '\\' && i + 1 < p.size()) {
            char n = p[i + 1];
            if (n == 'A' && !inClass) { o += "^"; i++; continue; }
            if (n == 'Z' && !inClass) { o += "$"; i++; continue; }
            o += ch;
            o += n;
            i++;
            continue;
        }
        if (inClass) { if (ch == ']') inClass = false; o += ch; continue; }
        if (ch == '[') { inClass = true; o += ch; if (i + 1 < p.size() && p[i + 1] == ']') { o += ']'; i++; } continue; }
        if ((flags & RE_X) && (ch == ' ' || ch == '\t' || ch == '\n')) continue;
        if ((flags & RE_X) && ch == '#') { while (i < p.size() && p[i] != '\n') i++; continue; }
        if (ch == '(') {
            if (p.compare(i, 4, "(?P<") == 0) {
                size_t e = p.find('>', i);
                if (e == std::string::npos) I.raise("ValueError", "re: niezamknięta nazwa grupy");
                c->names.resize(c->groups + 1);
                c->names[c->groups] = p.substr(i + 4, e - i - 4);
                c->groups++;
                o += '(';
                i = e;
                continue;
            }
            if (p.compare(i, 4, "(?P=") == 0) {
                size_t e = p.find(')', i);
                std::string nm = p.substr(i + 4, e - i - 4);
                size_t idx = 0;
                for (size_t k = 0; k < c->names.size(); k++) if (c->names[k] == nm) idx = k + 1;
                if (!idx) I.raise("ValueError", "re: nieznana grupa '" + nm + "'");
                o += "\\" + std::to_string(idx);
                i = e;
                continue;
            }
            if (i + 1 >= p.size() || p[i + 1] != '?') { c->groups++; c->names.resize(c->groups); }
            o += ch;
            continue;
        }
        if (ch == '.' && (flags & RE_S)) { o += "[\\s\\S]"; continue; }
        o += ch;
    }
    auto opts = std::regex::ECMAScript;
    if (flags & RE_I) opts |= std::regex::icase;
#if defined(_MSC_VER) || (defined(__cpp_lib_regex) || __cplusplus >= 201703L)
    if (flags & RE_M) opts |= std::regex::multiline;
#endif
    try {
        c->rx = std::regex(o, opts);
    } catch (std::regex_error& e) {
        I.raise("ValueError", "re: niepoprawne wyrażenie regularne '" + pat + "': " + e.what());
    }
    if (cache.size() > 256) cache.clear();
    cache[key] = c;
    return c;
}

ClassObj* g_matchCls = nullptr;
ClassObj* g_patternCls = nullptr;

int64_t cpOffset(const std::string& s, size_t byteOff) { return (int64_t)utf8Length(s.substr(0, byteOff)); }

Value makeMatch(Interp& I, const std::smatch& m, const std::string& s, const std::shared_ptr<Compiled>& c, size_t base) {
    Value inst = newInst(I, g_matchCls);
    std::vector<Value> groups, spans;
    for (size_t g = 0; g < m.size(); g++) {
        if (m[g].matched) {
            size_t st = base + (size_t)m.position(g);
            groups.push_back(mkStr(m[g].str()));
            spans.push_back(mkTuple({Value::integer(cpOffset(s, st)), Value::integer(cpOffset(s, st + (size_t)m.length(g)))}));
        } else {
            groups.push_back(Value());
            spans.push_back(mkTuple({Value::integer(-1), Value::integer(-1)}));
        }
    }
    F(inst, "_groups") = mkList(groups);
    F(inst, "_spans") = mkList(spans);
    std::vector<Value> names;
    for (auto& n : c->names) names.push_back(n.empty() ? Value() : mkStr(n));
    F(inst, "_names") = mkList(names);
    F(inst, "string") = mkStr(s);
    F(inst, "re") = mkStr(c->pattern);
    return inst;
}

size_t groupIndex(Interp& I, const Value& self, const Value& g) {
    auto& groups = as<ListObj>(F(self, "_groups"))->items;
    if (g.isInt()) {
        if (g.i < 0 || (size_t)g.i >= groups.size()) I.raise("IndexError", "re: brak grupy " + std::to_string(g.i));
        return (size_t)g.i;
    }
    if (isKind(g, Kind::Str)) {
        auto& names = as<ListObj>(F(self, "_names"))->items;
        for (size_t k = 0; k < names.size(); k++)
            if (isKind(names[k], Kind::Str) && as<StrObj>(names[k])->s == as<StrObj>(g)->s) return k + 1;
        I.raise("IndexError", "re: brak grupy '" + as<StrObj>(g)->s + "'");
    }
    I.raise("TypeError", "re: numer grupy musi być int lub str");
}
Value mGroup(Interp& I, Value self, Args& a) {
    auto& groups = as<ListObj>(F(self, "_groups"))->items;
    if (a.pos.empty()) return groups[0];
    if (a.pos.size() == 1) return groups[groupIndex(I, self, a.pos[0])];
    std::vector<Value> out;
    for (auto& g : a.pos) out.push_back(groups[groupIndex(I, self, g)]);
    return mkTuple(out);
}
Value mGroups(Interp& I, Value self, Args& a) {
    auto& groups = as<ListObj>(F(self, "_groups"))->items;
    Value d = argOrKw(a, 0, "default");
    std::vector<Value> out;
    for (size_t k = 1; k < groups.size(); k++) out.push_back(groups[k].isNone() ? d : groups[k]);
    (void)I;
    return mkTuple(out);
}
Value mGroupdict(Interp& I, Value self, Args&) {
    auto& groups = as<ListObj>(F(self, "_groups"))->items;
    auto& names = as<ListObj>(F(self, "_names"))->items;
    Value d = mkDict();
    for (size_t k = 0; k < names.size(); k++)
        if (isKind(names[k], Kind::Str) && k + 1 < groups.size()) as<DictObj>(d)->set(names[k], groups[k + 1]);
    (void)I;
    return d;
}
Value mSpan(Interp& I, Value self, Args& a) {
    size_t g = a.pos.empty() ? 0 : groupIndex(I, self, a.pos[0]);
    return as<ListObj>(F(self, "_spans"))->items[g];
}
Value mStart(Interp& I, Value self, Args& a) { return as<TupleObj>(mSpan(I, self, a))->items[0]; }
Value mEnd(Interp& I, Value self, Args& a) { return as<TupleObj>(mSpan(I, self, a))->items[1]; }
Value mGetitem(Interp& I, Value self, Args& a) { return mGroup(I, self, a); }
Value mRepr(Interp& I, Value self, Args&) {
    return mkStr("<re.Match span=" + I.repr(as<ListObj>(F(self, "_spans"))->items[0]) + ", match=" +
                 I.repr(as<ListObj>(F(self, "_groups"))->items[0]) + ">");
}
Value mBool(Interp&, Value, Args&) { return Value::boolean(true); }

// argumenty funkcji modułu re: (wzorzec | Pattern, tekst, ..., flags)
std::shared_ptr<Compiled> patArg(Interp& I, const Value& p, int flags) {
    if (isKind(p, Kind::Instance) && as<InstanceObj>(p)->cls == g_patternCls)
        return compileRe(I, as<StrObj>(F(p, "pattern"))->s, (int)F(p, "flags").i);
    if (!isKind(p, Kind::Str)) I.raise("TypeError", "re: wzorzec musi być tekstem");
    return compileRe(I, as<StrObj>(p)->s, flags);
}
int flagsArg(const Args& a, size_t idx) {
    Value f = argOrKw(a, idx, "flags", Value::integer(0));
    return f.isInt() ? (int)f.i : 0;
}

Value reSearchImpl(Interp& I, const Value& pat, const std::string& s, int flags, int mode) {   // 0 search, 1 match, 2 fullmatch
    auto c = patArg(I, pat, flags);
    std::smatch m;
    bool ok;
    if (mode == 2) ok = std::regex_match(s, m, c->rx);
    else ok = std::regex_search(s, m, c->rx, mode == 1 ? std::regex_constants::match_continuous : std::regex_constants::match_default);
    return ok ? makeMatch(I, m, s, c, 0) : Value();
}
Value reSearch(Interp& I, Value, Args& a) { argCount(I, a, 2, 3, "search"); return reSearchImpl(I, a.pos[0], argStr(I, a, 1, "search"), flagsArg(a, 2), 0); }
Value reMatch(Interp& I, Value, Args& a) { argCount(I, a, 2, 3, "match"); return reSearchImpl(I, a.pos[0], argStr(I, a, 1, "match"), flagsArg(a, 2), 1); }
Value reFullmatch(Interp& I, Value, Args& a) { argCount(I, a, 2, 3, "fullmatch"); return reSearchImpl(I, a.pos[0], argStr(I, a, 1, "fullmatch"), flagsArg(a, 2), 2); }

std::vector<Value> allMatches(Interp& I, const std::shared_ptr<Compiled>& c, const std::string& s) {
    std::vector<Value> out;
    for (auto it = std::sregex_iterator(s.begin(), s.end(), c->rx); it != std::sregex_iterator(); ++it)
        out.push_back(makeMatch(I, *it, s, c, 0));
    return out;
}
Value reFindall(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "findall");
    auto c = patArg(I, a.pos[0], flagsArg(a, 2));
    std::string s = argStr(I, a, 1, "findall");
    std::vector<Value> out;
    for (auto it = std::sregex_iterator(s.begin(), s.end(), c->rx); it != std::sregex_iterator(); ++it) {
        const std::smatch& m = *it;
        if (m.size() == 1) out.push_back(mkStr(m[0].str()));
        else if (m.size() == 2) out.push_back(mkStr(m[1].str()));
        else {
            std::vector<Value> g;
            for (size_t k = 1; k < m.size(); k++) g.push_back(mkStr(m[k].str()));
            out.push_back(mkTuple(g));
        }
    }
    return mkList(out);
}
Value reFinditer(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "finditer");
    return mkList(allMatches(I, patArg(I, a.pos[0], flagsArg(a, 2)), argStr(I, a, 1, "finditer")));
}
std::string expandRepl(Interp& I, const std::string& repl, const std::smatch& m, const std::shared_ptr<Compiled>& c) {
    std::string o;
    for (size_t i = 0; i < repl.size(); i++) {
        char ch = repl[i];
        if (ch != '\\' || i + 1 >= repl.size()) { o += ch; continue; }
        char n = repl[i + 1];
        if (std::isdigit((unsigned char)n)) {
            size_t j = i + 1, g = 0;
            while (j < repl.size() && std::isdigit((unsigned char)repl[j]) && j < i + 3) g = g * 10 + (repl[j++] - '0');
            if (g < m.size()) o += m[g].str();
            i = j - 1;
            continue;
        }
        if (n == 'g' && i + 2 < repl.size() && repl[i + 2] == '<') {
            size_t e = repl.find('>', i);
            std::string nm = repl.substr(i + 3, e - i - 3);
            size_t g = 0;
            if (!nm.empty() && std::isdigit((unsigned char)nm[0])) g = (size_t)std::stoul(nm);
            else {
                for (size_t k = 0; k < c->names.size(); k++) if (c->names[k] == nm) g = k + 1;
                if (!g) I.raise("IndexError", "re: brak grupy '" + nm + "'");
            }
            if (g < m.size()) o += m[g].str();
            i = e;
            continue;
        }
        if (n == 'n') { o += '\n'; i++; continue; }
        if (n == 't') { o += '\t'; i++; continue; }
        if (n == '\\') { o += '\\'; i++; continue; }
        o += ch;
    }
    return o;
}
Value reSubImpl(Interp& I, Args& a, bool withCount) {
    argCount(I, a, 3, 5, "sub");
    auto c = patArg(I, a.pos[0], flagsArg(a, 4));
    const Value& repl = a.pos[1];
    std::string s = argStr(I, a, 2, "sub");
    Value cntV = argOrKw(a, 3, "count", Value::integer(0));
    int64_t limit = cntV.isInt() ? cntV.i : 0, n = 0;
    std::string out;
    auto last = s.cbegin();
    for (auto it = std::sregex_iterator(s.begin(), s.end(), c->rx); it != std::sregex_iterator(); ++it) {
        if (limit > 0 && n >= limit) break;
        const std::smatch& m = *it;
        out.append(last, m[0].first);
        if (isKind(repl, Kind::Str)) out += expandRepl(I, as<StrObj>(repl)->s, m, c);
        else out += strOf(I, I.call1(repl, makeMatch(I, m, s, c, 0)));
        last = m[0].second;
        n++;
    }
    out.append(last, s.cend());
    if (withCount) return mkTuple({mkStr(out), Value::integer(n)});
    return mkStr(out);
}
Value reSub(Interp& I, Value, Args& a) { return reSubImpl(I, a, false); }
Value reSubn(Interp& I, Value, Args& a) { return reSubImpl(I, a, true); }
Value reSplit(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 4, "split");
    auto c = patArg(I, a.pos[0], flagsArg(a, 3));
    std::string s = argStr(I, a, 1, "split");
    Value mx = argOrKw(a, 2, "maxsplit", Value::integer(0));
    int64_t limit = mx.isInt() ? mx.i : 0, n = 0;
    std::vector<Value> out;
    auto last = s.cbegin();
    for (auto it = std::sregex_iterator(s.begin(), s.end(), c->rx); it != std::sregex_iterator(); ++it) {
        if (limit > 0 && n >= limit) break;
        const std::smatch& m = *it;
        if (m[0].length() == 0 && m[0].first == last && last != s.cbegin()) continue;
        out.push_back(mkStr(std::string(last, m[0].first)));
        for (size_t k = 1; k < m.size(); k++) out.push_back(m[k].matched ? mkStr(m[k].str()) : Value());
        last = m[0].second;
        n++;
    }
    out.push_back(mkStr(std::string(last, s.cend())));
    return mkList(out);
}
Value reEscape(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "escape");
    std::string o;
    for (char ch : argStr(I, a, 0, "escape")) {
        if (std::strchr("\\.^$|?*+()[]{}-/ #&~", ch) && ch) o += '\\';
        o += ch;
    }
    return mkStr(o);
}
Value reCompile(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "compile");
    int flags = flagsArg(a, 1);
    auto c = compileRe(I, argStr(I, a, 0, "compile"), flags);
    Value p = newInst(I, g_patternCls);
    F(p, "pattern") = mkStr(c->pattern);
    F(p, "flags") = Value::integer(c->flags);
    F(p, "groups") = Value::integer((int64_t)c->groups);
    return p;
}
// metody obiektu Pattern: ten sam kod, wzorzec jako pierwszy argument
Value patCall(Interp& I, Value self, Args& a, NativeFn f) {
    Args b;
    b.pos.push_back(self);
    for (auto& v : a.pos) b.pos.push_back(v);
    b.kw = a.kw;
    return f(I, Value(), b);
}
Value pSearch(Interp& I, Value s, Args& a) { return patCall(I, s, a, reSearch); }
Value pMatch(Interp& I, Value s, Args& a) { return patCall(I, s, a, reMatch); }
Value pFullmatch(Interp& I, Value s, Args& a) { return patCall(I, s, a, reFullmatch); }
Value pFindall(Interp& I, Value s, Args& a) { return patCall(I, s, a, reFindall); }
Value pFinditer(Interp& I, Value s, Args& a) { return patCall(I, s, a, reFinditer); }
Value pSub(Interp& I, Value s, Args& a) { return patCall(I, s, a, reSub); }
Value pSubn(Interp& I, Value s, Args& a) { return patCall(I, s, a, reSubn); }
Value pSplit(Interp& I, Value s, Args& a) { return patCall(I, s, a, reSplit); }
Value pRepr(Interp& I, Value self, Args&) { return mkStr("re.compile(" + I.repr(F(self, "pattern")) + ")"); }

// ======================================================================= datetime
// Kalendarz gregoriański: dni od 1970-01-01 (algorytm H. Hinnanta).
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
void civilFromDays(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += m <= 2;
}
int daysInMonth(int64_t y, int m) {
    static const int dm[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return m == 2 && leap ? 29 : dm[m - 1];
}

ClassObj* g_dtCls = nullptr;
ClassObj* g_dateCls = nullptr;
ClassObj* g_tdCls = nullptr;

// datetime / date przechowują pola jak w Pythonie; obliczenia na mikrosekundach od epoki
int64_t dtMicros(const Value& v) {
    int64_t y = F(v, "year").i, mo = F(v, "month").i, d = F(v, "day").i;
    int64_t days = daysFromCivil(y, (unsigned)mo, (unsigned)d);
    if (as<InstanceObj>(v)->cls == g_dateCls) return days * 86400000000LL;
    return ((days * 86400 + F(v, "hour").i * 3600 + F(v, "minute").i * 60 + F(v, "second").i) * 1000000LL) + F(v, "microsecond").i;
}
Value makeDt(Interp& I, int64_t micros, bool dateOnly) {
    int64_t days = micros >= 0 ? micros / 86400000000LL : -((-micros + 86400000000LL - 1) / 86400000000LL);
    int64_t rem = micros - days * 86400000000LL;
    int64_t y;
    unsigned m, d;
    civilFromDays(days, y, m, d);
    Value v = newInst(I, dateOnly ? g_dateCls : g_dtCls);
    F(v, "year") = Value::integer(y);
    F(v, "month") = Value::integer(m);
    F(v, "day") = Value::integer(d);
    if (!dateOnly) {
        F(v, "hour") = Value::integer(rem / 3600000000LL);
        F(v, "minute") = Value::integer(rem / 60000000LL % 60);
        F(v, "second") = Value::integer(rem / 1000000LL % 60);
        F(v, "microsecond") = Value::integer(rem % 1000000LL);
        F(v, "tzinfo") = Value();
        F(v, "fold") = Value::integer(0);
    }
    return v;
}
Value makeTd(Interp& I, int64_t micros) {
    Value v = newInst(I, g_tdCls);
    int64_t days = micros >= 0 ? micros / 86400000000LL : -((-micros + 86400000000LL - 1) / 86400000000LL);
    int64_t rem = micros - days * 86400000000LL;
    F(v, "days") = Value::integer(days);
    F(v, "seconds") = Value::integer(rem / 1000000LL);
    F(v, "microseconds") = Value::integer(rem % 1000000LL);
    F(v, "_us") = Value::integer(micros);
    return v;
}
int64_t tdMicros(const Value& v) { return F(v, "_us").i; }
// strefy czasowe (niżej)
Value fromUtc(Interp& I, int64_t utc, const Value& tz);
Value checkTz(Interp& I, const Value& tz);
Value tzOf(const Value& dt);
int64_t utcMicros(Interp& I, const Value& dt);

int64_t intArg(Interp& I, const Args& a, size_t i, const char* name, int64_t d) {
    Value v = argOrKw(a, i, name, Value::integer(d));
    if (!v.isInt()) I.raise("TypeError", std::string(name) + ": oczekiwano liczby całkowitej");
    return v.i;
}

Value dtCtor(Interp& I, Value self, Args& a) {
    bool dateOnly = as<ClassObj>(self) == g_dateCls;
    int64_t y = intArg(I, a, 0, "year", 1970), mo = intArg(I, a, 1, "month", 1), d = intArg(I, a, 2, "day", 1);
    if (mo < 1 || mo > 12) I.raise("ValueError", "miesiąc musi być w zakresie 1..12");
    if (d < 1 || d > daysInMonth(y, (int)mo)) I.raise("ValueError", "dzień poza zakresem miesiąca");
    int64_t h = dateOnly ? 0 : intArg(I, a, 3, "hour", 0), mi = dateOnly ? 0 : intArg(I, a, 4, "minute", 0);
    int64_t s = dateOnly ? 0 : intArg(I, a, 5, "second", 0), us = dateOnly ? 0 : intArg(I, a, 6, "microsecond", 0);
    if (h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 59 || us < 0 || us > 999999) I.raise("ValueError", "godzina poza zakresem");
    int64_t micros = ((daysFromCivil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + s) * 1000000LL) + us;
    Value v = makeDt(I, micros, dateOnly);
    if (!dateOnly) {
        F(v, "tzinfo") = checkTz(I, argOrKw(a, 7, "tzinfo"));
        Value fold = argOrKw(a, 8, "fold", Value::integer(0));
        if (!fold.isInt() || (fold.i != 0 && fold.i != 1)) I.raise("ValueError", "fold musi być 0 albo 1");
        F(v, "fold") = fold;
    }
    return v;
}
Value tdCtor(Interp& I, Value, Args& a) {
    double us = 0;
    const char* names[] = {"days", "seconds", "microseconds", "milliseconds", "minutes", "hours", "weeks"};
    const double mult[] = {86400e6, 1e6, 1, 1e3, 60e6, 3600e6, 604800e6};
    for (int k = 0; k < 7; k++) {
        Value v = argOrKw(a, (size_t)k, names[k], Value::integer(0));
        if (!v.isNum()) I.raise("TypeError", std::string("timedelta: ") + names[k] + " musi być liczbą");
        us += v.num() * mult[k];
    }
    return makeTd(I, (int64_t)std::llround(us));
}

void localTm(std::time_t t, std::tm& out) {
#ifdef _WIN32
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
}
int64_t localOffsetSeconds(std::time_t t) {
    std::tm lt;
    localTm(t, lt);
    int64_t localSecs = daysFromCivil(lt.tm_year + 1900, (unsigned)lt.tm_mon + 1, (unsigned)lt.tm_mday) * 86400 + lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
    return localSecs - (int64_t)t;
}
int64_t nowMicrosUtc() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
Value dtNow(Interp& I, Value, Args& a) {
    int64_t u = nowMicrosUtc();
    Value tz = checkTz(I, argOrKw(a, 0, "tz"));
    if (!tz.isNone()) return fromUtc(I, u, tz);   // datetime.now(ZoneInfo("Europe/Warsaw"))
    return makeDt(I, u + localOffsetSeconds((std::time_t)(u / 1000000)) * 1000000LL, false);
}
Value dtUtcnow(Interp& I, Value, Args&) { return makeDt(I, nowMicrosUtc(), false); }
Value dateToday(Interp& I, Value, Args&) {
    int64_t u = nowMicrosUtc();
    return makeDt(I, u + localOffsetSeconds((std::time_t)(u / 1000000)) * 1000000LL, true);
}
Value dtFromtimestamp(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "fromtimestamp");
    double ts = argNum(I, a, 0, "fromtimestamp");
    int64_t u = (int64_t)std::llround(ts * 1e6);
    Value tz = checkTz(I, argOrKw(a, 1, "tz"));
    if (!tz.isNone()) return fromUtc(I, u, tz);
    return makeDt(I, u + localOffsetSeconds((std::time_t)ts) * 1000000LL, false);
}
Value dtTimestamp(Interp& I, Value self, Args&) {
    if (!tzOf(self).isNone()) return Value::flt((double)utcMicros(I, self) / 1e6);
    int64_t local = dtMicros(self);
    std::time_t guess = (std::time_t)(local / 1000000);
    int64_t off = localOffsetSeconds(guess);
    (void)I;
    return Value::flt((double)(local - off * 1000000LL) / 1e6);
}

// ---------------------------------------------------------------- strefy czasowe
// tzinfo: none (czas lokalny bez strefy), timezone (stałe przesunięcie) albo ZoneInfo (baza IANA:
// w MSVC std::chrono::tzdb z ICU systemu Windows 10+, gdzie indziej pliki systemowe). datetime ze strefą trzyma czas ścienny
// (jak w Pythonie); porównania, odejmowanie i timestamp() liczą w UTC.
#ifdef _MSC_VER
#define AX_TZDB 1
#endif
ClassObj* g_tzCls = nullptr;
ClassObj* g_ziCls = nullptr;
Value g_utc;
bool isInstOf(const Value& v, ClassObj* c) { return c && isKind(v, Kind::Instance) && as<InstanceObj>(v)->cls == c; }
bool isTz(const Value& v) { return isInstOf(v, g_tzCls) || isInstOf(v, g_ziCls); }
Value tzOf(const Value& dt) { return isInstOf(dt, g_dtCls) ? F(dt, "tzinfo") : Value(); }
int64_t floorDiv(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

#ifdef AX_TZDB
const std::chrono::time_zone* zoneOf(Interp& I, const std::string& key) {
    static std::map<std::string, const std::chrono::time_zone*> cache;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    const std::chrono::time_zone* z = nullptr;
    try { z = std::chrono::locate_zone(key); }
    catch (std::exception&) { I.raise("KeyError", "ZoneInfo: nieznana strefa czasowa '" + key + "' (np. 'Europe/Warsaw', 'UTC')"); }
    cache[key] = z;
    return z;
}
#else
// Linux i macOS: pliki TZif z systemowej bazy stref. std::chrono::tzdb nie ma w libc++ i GCC przed 14, a w GCC 15 podaje
// złe przesunięcia części stref (np. America/Sao_Paulo).
struct ZoneInfoAt { int64_t off = 0; std::string abbrev; };
struct ZoneFile {
    struct Rule { char kind = 0; int m = 0, w = 0, d = 0; int64_t time = 7200; };
    std::vector<int64_t> at;
    std::vector<unsigned char> idx;
    std::vector<ZoneInfoAt> types;
    // reguła na czas po ostatniej zmianie zapisanej w pliku, np. CET-1CEST,M3.5.0,M10.5.0/3
    bool tail = false, dst = false;
    ZoneInfoAt std_, dst_;
    Rule start, end;

    static int64_t daysFrom(int64_t y, int m, int d) {      // dni od 1970-01-01
        y -= m <= 2;
        const int64_t era = floorDiv(y, 400), yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
        return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    }
    static int64_t yearOf(int64_t days) {
        int64_t y = 1970 + floorDiv(days, 366);
        while (daysFrom(y + 1, 1, 1) <= days) y++;
        while (daysFrom(y, 1, 1) > days) y--;
        return y;
    }
    static int64_t when(const Rule& r, int64_t y) {         // chwila zmiany: czas ścienny w sekundach
        const bool leap = daysFrom(y, 3, 1) - daysFrom(y, 2, 1) == 29;
        int64_t day;
        if (r.kind == 'M') {
            const int64_t first = daysFrom(y, r.m, 1), next = r.m == 12 ? daysFrom(y + 1, 1, 1) : daysFrom(y, r.m + 1, 1);
            const int64_t wd = ((first + 4) % 7 + 7) % 7;     // 1970-01-01 to czwartek
            day = first + (r.d - wd + 7) % 7 + (r.w - 1) * 7;
            while (day >= next) day -= 7;
        } else if (r.kind == 'J') day = daysFrom(y, 1, 1) + r.d - 1 + (leap && r.d >= 60 ? 1 : 0);
        else day = daysFrom(y, 1, 1) + r.d;
        return day * 86400 + r.time;
    }
    ZoneInfoAt utc(int64_t t) const {
        if (!at.empty() && (t < at.back() || !tail)) {
            const size_t k = (size_t)(std::upper_bound(at.begin(), at.end(), t) - at.begin());
            return types[k ? idx[k - 1] : 0];
        }
        if (!tail) return types[0];
        if (!dst) return std_;
        const int64_t y = yearOf(floorDiv(t + std_.off, 86400));
        const int64_t a = when(start, y) - std_.off, b = when(end, y) - dst_.off;
        return (a < b ? t >= a && t < b : t >= a || t < b) ? dst_ : std_;
    }
    ZoneInfoAt local(int64_t s, int fold) const {
        const ZoneInfoAt a = utc(s - 86400), b = utc(s + 86400);
        const ZoneInfoAt x = utc(s - a.off), y = utc(s - b.off);
        const bool okA = x.off == a.off, okB = y.off == b.off;
        if (okA != okB) return okA ? x : y;
        return a.off == b.off ? x : fold ? b : a;            // godzina powtórzona albo pominięta
    }

    bool parseTail(const std::string& s) {
        size_t p = 0;
        auto name = [&] {
            std::string n;
            if (p < s.size() && s[p] == '<') { for (p++; p < s.size() && s[p] != '>'; p++) n += s[p]; p++; }
            else while (p < s.size() && std::isalpha((unsigned char)s[p])) n += s[p++];
            return n;
        };
        auto num = [&] { int64_t v = 0; while (p < s.size() && std::isdigit((unsigned char)s[p])) v = v * 10 + (s[p++] - '0'); return v; };
        auto time = [&] {
            int64_t sign = 1, v = 0;
            if (p < s.size() && (s[p] == '-' || s[p] == '+')) sign = s[p++] == '-' ? -1 : 1;
            v = num() * 3600;
            if (p < s.size() && s[p] == ':') { p++; v += num() * 60; }
            if (p < s.size() && s[p] == ':') { p++; v += num(); }
            return sign * v;
        };
        auto rule = [&](Rule& r) {
            if (p >= s.size() || s[p] != ',') return false;
            p++;
            if (p < s.size() && s[p] == 'M') { r.kind = 'M'; p++; r.m = (int)num(); p++; r.w = (int)num(); p++; r.d = (int)num(); if (r.m < 1 || r.m > 12) return false; }
            else { r.kind = 'D'; if (p < s.size() && s[p] == 'J') { r.kind = 'J'; p++; } r.d = (int)num(); }
            if (p < s.size() && s[p] == '/') { p++; r.time = time(); }
            return true;
        };
        std_.abbrev = name();
        if (std_.abbrev.empty() || p >= s.size()) return false;
        std_.off = -time();
        if (p >= s.size()) return true;
        dst_.abbrev = name();
        dst_.off = p < s.size() && s[p] != ',' ? -time() : std_.off + 3600;
        return dst = rule(start) && rule(end);
    }
    bool parse(const std::string& f) {
        size_t p = 0;
        auto be = [&](size_t n) {
            uint64_t v = 0;
            for (size_t k = 0; k < n; k++) v = v << 8 | (p + k < f.size() ? (unsigned char)f[p + k] : 0);
            p += n;
            return n == 4 ? (int64_t)(int32_t)(uint32_t)v : (int64_t)v;
        };
        for (int pass = 0; pass < 2; pass++) {
            if (f.compare(p, 4, "TZif") != 0) return false;
            const bool v2 = f.size() > p + 4 && f[p + 4] >= '2';
            p += 20;
            int64_t c[6];                                    // isut, isstd, leap, time, type, char
            for (auto& x : c) { x = be(4); if (x < 0 || x > (int64_t)f.size()) return false; }
            const size_t w = pass ? 8 : 4;
            if (!pass && v2) { p += (size_t)(c[3] * 5 + c[4] * 6 + c[5] + c[2] * 8 + c[1] + c[0]); if (p >= f.size()) return false; continue; }
            for (int64_t k = 0; k < c[3]; k++) at.push_back(be(w));
            for (int64_t k = 0; k < c[3]; k++) idx.push_back((unsigned char)be(1));
            std::vector<size_t> ab;
            for (int64_t k = 0; k < c[4]; k++) { ZoneInfoAt z; z.off = be(4); be(1); ab.push_back((size_t)be(1)); types.push_back(z); }
            if (p + (size_t)c[5] > f.size() || types.empty()) return false;
            for (size_t k = 0; k < types.size(); k++) if (ab[k] < (size_t)c[5]) types[k].abbrev = f.c_str() + p + ab[k];
            for (unsigned char k : idx) if (k >= types.size()) return false;
            p += (size_t)(c[5] + c[2] * (int64_t)(w + 4) + c[1] + c[0]);
            if (pass && p < f.size() && f[p] == '\n') { const size_t e = f.find('\n', p + 1); if (e != std::string::npos) tail = parseTail(f.substr(p + 1, e - p - 1)); }
            return true;
        }
        return false;
    }
};
std::string zoneDir() {
    std::error_code ec;
    for (const char* d : {"/usr/share/zoneinfo", "/var/db/timezone/zoneinfo", "/usr/lib/zoneinfo"}) if (std::filesystem::is_directory(d, ec)) return d;
    return "";
}
const ZoneFile* zoneOf(Interp& I, const std::string& key) {
    static std::map<std::string, std::unique_ptr<ZoneFile>> cache;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second.get();
    const std::string dir = zoneDir();
    if (dir.empty()) I.raise("OSError", "ZoneInfo: brak systemowej bazy stref czasowych (zainstaluj pakiet tzdata)");
    auto z = std::make_unique<ZoneFile>();
    std::string data;
    if (!key.empty() && key[0] != '/' && key.find("..") == std::string::npos) {
        std::ifstream f(dir + "/" + key, std::ios::binary);
        data.assign(std::istreambuf_iterator<char>(f), {});
    }
    if (!z->parse(data)) I.raise("KeyError", "ZoneInfo: nieznana strefa czasowa '" + key + "' (np. 'Europe/Warsaw', 'UTC')");
    return (cache[key] = std::move(z)).get();
}
#endif

// "+01:00" (colon) albo "+0100"; sekundy tylko gdy niezerowe
std::string offStr(int64_t sec, bool colon) {
    char b[24];
    int64_t a = sec < 0 ? -sec : sec;
    std::snprintf(b, sizeof b, colon ? "%c%02lld:%02lld" : "%c%02lld%02lld", sec < 0 ? '-' : '+', (long long)(a / 3600), (long long)(a / 60 % 60));
    std::string s = b;
    if (a % 60) { std::snprintf(b, sizeof b, colon ? ":%02lld" : "%02lld", (long long)(a % 60)); s += b; }
    return s;
}

// przesunięcie strefy w sekundach (i jej nazwa); micros: czas ścienny w tej strefie albo (isUtc) czas UTC.
// Czas ścienny niejednoznaczny / nieistniejący (zmiana czasu) — wariant sprzed zmiany, jak fold = 0 w Pythonie.
// fold = 1: drugie wystąpienie godziny powtórzonej przy zmianie czasu (jak datetime.fold w Pythonie)
int64_t tzOffset(Interp& I, const Value& tz, int64_t micros, bool isUtc, std::string* name = nullptr, int fold = 0) {
    if (isInstOf(tz, g_tzCls)) {
        int64_t off = F(tz, "__off__").i;
        if (name) {
            Value n = F(tz, "__name__");
            *name = !n.isNone() ? I.str(n) : off == 0 ? "UTC" : "UTC" + offStr(off, true);
        }
        return off;
    }
    if (isInstOf(tz, g_ziCls)) {
#ifdef AX_TZDB
        using namespace std::chrono;
        auto* z = zoneOf(I, I.str(F(tz, "key")));
        seconds s{floorDiv(micros, 1000000)};
        if (isUtc) {
            auto info = z->get_info(sys_seconds{s});
            if (name) *name = zoneAbbrev(I.str(F(tz, "key")), info.offset.count());
            return info.offset.count();
        }
        auto li = z->get_info(local_seconds{s});
        const sys_info& inf = fold && li.result != local_info::unique ? li.second : li.first;
        if (name) *name = zoneAbbrev(I.str(F(tz, "key")), inf.offset.count());
        return inf.offset.count();
#else
        const ZoneFile* z = zoneOf(I, I.str(F(tz, "key")));
        const int64_t s = floorDiv(micros, 1000000);
        const ZoneInfoAt inf = isUtc ? z->utc(s) : z->local(s, fold);
        if (name) *name = inf.abbrev;
        return inf.off;
#endif
    }
    I.raise("TypeError", "tzinfo musi być timezone albo ZoneInfo, nie '" + I.typeName(tz) + "'");
}
int foldOf(const Value& dt) { return isInstOf(dt, g_dtCls) && F(dt, "fold").isInt() ? (int)F(dt, "fold").i : 0; }
// przesunięcie strefy datetime (musi mieć tzinfo)
int64_t dtOffset(Interp& I, const Value& dt, std::string* name = nullptr) { return tzOffset(I, tzOf(dt), dtMicros(dt), false, name, foldOf(dt)); }
// czas UTC (mikrosekundy) dla datetime; bez strefy — czas lokalny systemu
int64_t utcMicros(Interp& I, const Value& dt) {
    int64_t wall = dtMicros(dt);
    if (tzOf(dt).isNone()) return wall - localOffsetSeconds((std::time_t)floorDiv(wall, 1000000)) * 1000000LL;
    return wall - dtOffset(I, dt) * 1000000LL;
}
Value fromUtc(Interp& I, int64_t utc, const Value& tz) {
    int64_t off = tzOffset(I, tz, utc, true), wall = utc + off * 1000000LL;
    Value dt = makeDt(I, wall, false);
    F(dt, "tzinfo") = tz;
    if (tzOffset(I, tz, wall, false) != off) F(dt, "fold") = Value::integer(1);   // druga 02:30 przy cofnięciu zegara
    return dt;
}
Value checkTz(Interp& I, const Value& tz) {
    if (!tz.isNone() && !isTz(tz)) I.raise("TypeError", "tzinfo musi być timezone, ZoneInfo albo none, nie '" + I.typeName(tz) + "'");
    return tz;
}

// timezone(timedelta(hours = 2), "CEST") — stałe przesunięcie
Value tzCtor(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "timezone");
    if (!isInstOf(a.pos[0], g_tdCls)) I.raise("TypeError", "timezone(): przesunięcie musi być timedelta");
    int64_t us = tdMicros(a.pos[0]);
    if (us % 1000000) I.raise("ValueError", "timezone(): przesunięcie musi być w pełnych sekundach");
    if (us <= -86400000000LL || us >= 86400000000LL) I.raise("ValueError", "timezone(): przesunięcie musi być mniejsze niż 24 godziny");
    Value v = newInst(I, g_tzCls);
    F(v, "__off__") = Value::integer(us / 1000000);
    F(v, "__name__") = a.pos.size() > 1 ? mkStr(argStr(I, a, 1, "timezone")) : Value();
    return v;
}
Value tzUtcoffset(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 1, "utcoffset");
    const Value dt = a.pos.empty() ? Value() : a.pos[0];
    if (isInstOf(self, g_ziCls) && dt.isNone()) return Value();
    return makeTd(I, tzOffset(I, self, isInstOf(dt, g_dtCls) ? dtMicros(dt) : 0, false, nullptr, foldOf(dt)) * 1000000LL);
}
Value tzTzname(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 1, "tzname");
    const Value dt = a.pos.empty() ? Value() : a.pos[0];
    if (isInstOf(self, g_ziCls) && dt.isNone()) return Value();
    std::string n;
    tzOffset(I, self, isInstOf(dt, g_dtCls) ? dtMicros(dt) : 0, false, &n, foldOf(dt));
    return mkStr(n);
}
Value tzStr(Interp& I, Value self, Args&) {
    if (isInstOf(self, g_ziCls)) return mkStr(I.str(F(self, "key")));
    std::string n;
    tzOffset(I, self, 0, true, &n);
    return mkStr(n);
}
Value tzRepr(Interp& I, Value self, Args&) {
    if (isInstOf(self, g_ziCls)) return mkStr("zoneinfo.ZoneInfo(key='" + I.str(F(self, "key")) + "')");
    int64_t off = F(self, "__off__").i;
    Value n = F(self, "__name__");
    if (off == 0 && n.isNone()) return mkStr("timezone.utc");
    return mkStr("timezone(timedelta(seconds=" + std::to_string(off) + ")" + (n.isNone() ? "" : ", '" + I.str(n) + "'") + ")");
}
Value tzEq(Interp& I, Value self, Args& a) {
    const Value& o = a.pos[0];
    if (isInstOf(self, g_ziCls)) return Value::boolean(isInstOf(o, g_ziCls) && I.str(F(o, "key")) == I.str(F(self, "key")));
    return Value::boolean(isInstOf(o, g_tzCls) && F(o, "__off__").i == F(self, "__off__").i);
}
Value tzHash(Interp& I, Value self, Args&) {
    if (isInstOf(self, g_ziCls)) return Value::integer((int64_t)std::hash<std::string>{}(I.str(F(self, "key"))));
    return Value::integer(F(self, "__off__").i);
}
Value ziCtor(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "ZoneInfo");
    std::string key = argStr(I, a, 0, "ZoneInfo");
    zoneOf(I, key);
    Value v = newInst(I, g_ziCls);
    F(v, "key") = mkStr(key);
    return v;
}
Value ziAvailable(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 0, "available_timezones");
    std::vector<Value> names;
#ifdef AX_TZDB
    try {
        for (auto& z : std::chrono::get_tzdb().zones) names.push_back(mkStr(std::string(z.name())));
    } catch (std::exception& e) { I.raise("OSError", std::string("available_timezones(): ") + e.what()); }
#else
    const std::string dir = zoneDir();
    std::error_code ec;
    if (!dir.empty()) for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string rel = it->path().string().substr(dir.size() + 1);
        if (it->is_directory(ec)) { if (rel == "posix" || rel == "right") it.disable_recursion_pending(); continue; }
        std::ifstream f(it->path(), std::ios::binary);
        char m[4] = {};
        if (f.read(m, 4) && std::memcmp(m, "TZif", 4) == 0 && rel != "posixrules" && rel != "localtime") names.push_back(mkStr(rel));
    }
#endif
    auto set = makeObj<SetObj>();
    for (auto& n : names) set->d.set(n, Value());
    return Value::obj(set);
}

// metody datetime związane ze strefą
Value dtAstimezone(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 1, "astimezone");
    Value tz = checkTz(I, argOrKw(a, 0, "tz"));
    int64_t utc = utcMicros(I, self);
    if (tz.isNone()) return makeDt(I, utc + localOffsetSeconds((std::time_t)floorDiv(utc, 1000000)) * 1000000LL, false);   // czas lokalny
    return fromUtc(I, utc, tz);
}
Value dtUtcoffset(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "utcoffset");
    return tzOf(self).isNone() ? Value() : makeTd(I, dtOffset(I, self) * 1000000LL);
}
Value dtTzname(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "tzname");
    if (tzOf(self).isNone()) return Value();
    std::string n;
    dtOffset(I, self, &n);
    return mkStr(n);
}

const char* kDaysEn[] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
const char* kDaysPl[] = {"poniedziałek", "wtorek", "środa", "czwartek", "piątek", "sobota", "niedziela"};
const char* kDaysPlShort[] = {"pon", "wt", "śr", "czw", "pt", "sob", "niedz"};
const char* kMonthsEn[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
const char* kMonthsPl[] = {"styczeń", "luty", "marzec", "kwiecień", "maj", "czerwiec", "lipiec", "sierpień", "wrzesień", "październik", "listopad", "grudzień"};
const char* kMonthsPlGen[] = {"stycznia", "lutego", "marca", "kwietnia", "maja", "czerwca", "lipca", "sierpnia", "września", "października", "listopada", "grudnia"};
const char* kMonthsPlShort[] = {"sty", "lut", "mar", "kwi", "maj", "cze", "lip", "sie", "wrz", "paź", "lis", "gru"};

int weekdayOf(const Value& v) {
    int64_t days = daysFromCivil(F(v, "year").i, (unsigned)F(v, "month").i, (unsigned)F(v, "day").i);
    int64_t w = (days + 3) % 7;   // 1970-01-01 to czwartek
    return (int)(w < 0 ? w + 7 : w);
}

std::string strftimeImpl(Interp& I, const Value& v, const std::string& fmt, bool pl) {
    bool isDt = as<InstanceObj>(v)->cls == g_dtCls;
    int64_t y = F(v, "year").i, mo = F(v, "month").i, d = F(v, "day").i;
    int64_t h = isDt ? F(v, "hour").i : 0, mi = isDt ? F(v, "minute").i : 0, s = isDt ? F(v, "second").i : 0;
    int64_t us = isDt ? F(v, "microsecond").i : 0;
    int wd = weekdayOf(v);
    std::string o;
    char b[32];
    for (size_t i = 0; i < fmt.size(); i++) {
        if (fmt[i] != '%' || i + 1 >= fmt.size()) { o += fmt[i]; continue; }
        char c = fmt[++i];
        switch (c) {
            case 'Y': std::snprintf(b, sizeof b, "%04lld", (long long)y); o += b; break;
            case 'y': std::snprintf(b, sizeof b, "%02lld", (long long)(y % 100)); o += b; break;
            case 'm': std::snprintf(b, sizeof b, "%02lld", (long long)mo); o += b; break;
            case 'd': std::snprintf(b, sizeof b, "%02lld", (long long)d); o += b; break;
            case 'e': o += std::to_string(d); break;
            case 'H': std::snprintf(b, sizeof b, "%02lld", (long long)h); o += b; break;
            case 'I': std::snprintf(b, sizeof b, "%02lld", (long long)(h % 12 == 0 ? 12 : h % 12)); o += b; break;
            case 'p': o += h < 12 ? "AM" : "PM"; break;
            case 'M': std::snprintf(b, sizeof b, "%02lld", (long long)mi); o += b; break;
            case 'S': std::snprintf(b, sizeof b, "%02lld", (long long)s); o += b; break;
            case 'f': std::snprintf(b, sizeof b, "%06lld", (long long)us); o += b; break;
            case 'j': {
                int64_t doy = daysFromCivil(y, (unsigned)mo, (unsigned)d) - daysFromCivil(y, 1, 1) + 1;
                std::snprintf(b, sizeof b, "%03lld", (long long)doy);
                o += b;
                break;
            }
            case 'A': o += pl ? kDaysPl[wd] : kDaysEn[wd]; break;
            case 'a': o += pl ? std::string(kDaysPlShort[wd]) : std::string(kDaysEn[wd]).substr(0, 3); break;
            case 'B': o += pl ? kMonthsPl[mo - 1] : kMonthsEn[mo - 1]; break;
            case 'b': o += pl ? std::string(kMonthsPlShort[mo - 1]) : std::string(kMonthsEn[mo - 1]).substr(0, 3); break;
            case 'i': o += kMonthsPlGen[mo - 1]; break;   // dopełniacz: 16 listopada 2026
            case 'u': o += std::to_string(wd + 1); break;
            case 'w': o += std::to_string((wd + 1) % 7); break;
            case 'z': case 'Z': {   // przesunięcie +0100 / nazwa strefy; puste bez strefy (jak w Pythonie)
                if (tzOf(v).isNone()) break;
                std::string n;
                int64_t off = dtOffset(I, v, &n);
                o += c == 'z' ? offStr(off, false) : n;
                break;
            }
            case 'F': o += strftimeImpl(I, v, "%Y-%m-%d", pl); break;
            case 'T': o += strftimeImpl(I, v, "%H:%M:%S", pl); break;
            case '%': o += '%'; break;
            default: o += '%'; o += c;
        }
    }
    return o;
}
Value dtStrftime(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 2, "strftime");
    Value lang = argOrKw(a, 1, "lang", mkStr("en"));
    return mkStr(strftimeImpl(I, self, argStr(I, a, 0, "strftime"), I.str(lang) == "pl"));
}
Value dtIsoformat(Interp& I, Value self, Args& a) {
    if (as<InstanceObj>(self)->cls == g_dateCls) return mkStr(strftimeImpl(I, self, "%Y-%m-%d", false));
    std::string sep = a.pos.empty() ? "T" : argStr(I, a, 0, "isoformat");
    std::string r = strftimeImpl(I, self, "%Y-%m-%d" + sep + "%H:%M:%S", false);
    if (F(self, "microsecond").i) r += strftimeImpl(I, self, ".%f", false);
    if (!tzOf(self).isNone()) r += offStr(dtOffset(I, self), true);
    return mkStr(r);
}
Value dtStr(Interp& I, Value self, Args&) {
    Args a;
    a.pos.push_back(mkStr(" "));
    return dtIsoformat(I, self, a);
}
Value dtRepr(Interp& I, Value self, Args&) {
    bool isDt = as<InstanceObj>(self)->cls == g_dtCls;
    std::string r = std::string(isDt ? "datetime(" : "date(") + std::to_string(F(self, "year").i) + ", " +
                    std::to_string(F(self, "month").i) + ", " + std::to_string(F(self, "day").i);
    if (isDt) {
        r += ", " + std::to_string(F(self, "hour").i) + ", " + std::to_string(F(self, "minute").i) + ", " + std::to_string(F(self, "second").i);
        if (F(self, "microsecond").i) r += ", " + std::to_string(F(self, "microsecond").i);
        Value tz = tzOf(self);
        if (foldOf(self)) r += ", fold=1";
        if (!tz.isNone()) r += ", tzinfo=" + I.repr(tz);
    }
    return mkStr(r + ")");
}
Value dtWeekday(Interp&, Value self, Args&) { return Value::integer(weekdayOf(self)); }
Value dtIsoweekday(Interp&, Value self, Args&) { return Value::integer(weekdayOf(self) + 1); }
Value dtDate(Interp& I, Value self, Args&) { return makeDt(I, dtMicros(self), true); }
Value dtReplace(Interp& I, Value self, Args& a) {
    bool isDt = as<InstanceObj>(self)->cls == g_dtCls;
    Args b;
    for (const char* f : {"year", "month", "day", "hour", "minute", "second", "microsecond"}) {
        if (!isDt && std::strcmp(f, "hour") == 0) break;
        Value v = kw(a, f, F(self, f));
        b.pos.push_back(v);
    }
    if (isDt) { b.pos.push_back(kw(a, "tzinfo", F(self, "tzinfo"))); b.pos.push_back(kw(a, "fold", F(self, "fold"))); }
    return dtCtor(I, Value::obj(refOf(I, isDt ? g_dtCls : g_dateCls)), b);
}
Value dtAdd(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "__add__");
    if (!isKind(a.pos[0], Kind::Instance) || as<InstanceObj>(a.pos[0])->cls != g_tdCls)
        I.raise("TypeError", "do daty można dodać tylko timedelta");
    Value r = makeDt(I, dtMicros(self) + tdMicros(a.pos[0]), as<InstanceObj>(self)->cls == g_dateCls);
    if (isInstOf(r, g_dtCls)) F(r, "tzinfo") = tzOf(self);
    return r;
}
Value dtSub(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "__sub__");
    const Value& o = a.pos[0];
    if (isKind(o, Kind::Instance) && as<InstanceObj>(o)->cls == g_tdCls) {
        Value r = makeDt(I, dtMicros(self) - tdMicros(o), as<InstanceObj>(self)->cls == g_dateCls);
        if (isInstOf(r, g_dtCls)) F(r, "tzinfo") = tzOf(self);
        return r;
    }
    if (isKind(o, Kind::Instance) && (as<InstanceObj>(o)->cls == g_dtCls || as<InstanceObj>(o)->cls == g_dateCls)) {
        bool az = !tzOf(self).isNone(), bz = !tzOf(o).isNone();
        if (az != bz) I.raise("TypeError", "nie można odjąć daty ze strefą czasową i daty bez strefy");
        if (az) return makeTd(I, utcMicros(I, self) - utcMicros(I, o));
        return makeTd(I, dtMicros(self) - dtMicros(o));
    }
    I.raise("TypeError", "od daty można odjąć timedelta albo inną datę");
}
bool sameKind(const Value& a, const Value& b) {
    return isKind(b, Kind::Instance) && as<InstanceObj>(a)->cls == as<InstanceObj>(b)->cls;
}
// daty ze strefą porównywane w UTC; ze strefą i bez — różne (==), a < zgłasza błąd (jak w Pythonie)
Value dtEq(Interp& I, Value self, Args& a) {
    const Value& o = a.pos[0];
    if (!sameKind(self, o)) return Value::boolean(false);
    bool az = !tzOf(self).isNone(), bz = !tzOf(o).isNone();
    if (az != bz) return Value::boolean(false);
    return Value::boolean(az ? utcMicros(I, self) == utcMicros(I, o) : dtMicros(self) == dtMicros(o));
}
Value dtLt(Interp& I, Value self, Args& a) {
    const Value& o = a.pos[0];
    if (!sameKind(self, o)) I.raise("TypeError", "nie można porównać daty z '" + I.typeName(o) + "'");
    bool az = !tzOf(self).isNone(), bz = !tzOf(o).isNone();
    if (az != bz) I.raise("TypeError", "nie można porównać daty ze strefą czasową i daty bez strefy");
    return Value::boolean(az ? utcMicros(I, self) < utcMicros(I, o) : dtMicros(self) < dtMicros(o));
}
Value dtHash(Interp& I, Value self, Args&) { return Value::integer(tzOf(self).isNone() ? dtMicros(self) : utcMicros(I, self)); }
Value dtFromiso(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "fromisoformat");
    std::string s = argStr(I, a, 0, "fromisoformat");
    Value tz;
    if (s.size() > 11 && (s[10] == 'T' || s[10] == ' ')) {   // 2026-11-26T10:00:00+01:00 / ...Z
        size_t p = s.find_first_of("Z+-", 11);
        if (p != std::string::npos) {
            std::string suf = s.substr(p);
            s = s.substr(0, p);
            int64_t off = 0;
            if (suf != "Z") {
                int hh = 0, mm = 0, ss = 0;
                int n = std::sscanf(suf.c_str() + 1, "%2d:%2d:%2d", &hh, &mm, &ss);
                if (n < 1 || (n == 1 && suf.size() > 3)) n = std::sscanf(suf.c_str() + 1, "%2d%2d%2d", &hh, &mm, &ss);   // +0100
                if (n < 1) I.raise("ValueError", "niepoprawna strefa czasowa w dacie ISO: '" + suf + "'");
                off = (suf[0] == '-' ? -1 : 1) * (hh * 3600 + mm * 60 + ss);
            }
            Args ta;
            ta.pos.push_back(makeTd(I, off * 1000000LL));
            tz = off == 0 ? g_utc : tzCtor(I, Value(), ta);
        }
    }
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    long us = 0;
    int n = std::sscanf(s.c_str(), "%d-%d-%d", &y, &mo, &d);
    if (n != 3) I.raise("ValueError", "niepoprawna data ISO: '" + s + "'");
    if (s.size() > 10 && (s[10] == 'T' || s[10] == ' ')) {
        char frac[16] = {0};
        int m2 = std::sscanf(s.c_str() + 11, "%d:%d:%d.%15[0-9]", &h, &mi, &sec, frac);
        if (m2 < 2) I.raise("ValueError", "niepoprawny czas ISO: '" + s + "'");
        if (frac[0]) { std::string f = frac; f.resize(6, '0'); us = std::strtol(f.c_str(), nullptr, 10); }
    }
    Args b;
    for (long long x : {(long long)y, (long long)mo, (long long)d, (long long)h, (long long)mi, (long long)sec, (long long)us}) b.pos.push_back(Value::integer(x));
    if (as<ClassObj>(self) == g_dateCls) b.pos.resize(3);
    else b.pos.push_back(tz);
    return dtCtor(I, self, b);
}
Value dtStrptime(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "strptime");
    std::string s = argStr(I, a, 0, "strptime"), f = argStr(I, a, 1, "strptime");
    int64_t vals[7] = {1900, 1, 1, 0, 0, 0, 0};
    size_t si = 0;
    for (size_t fi = 0; fi < f.size(); fi++) {
        if (f[fi] != '%' || fi + 1 >= f.size()) {
            if (si >= s.size() || s[si] != f[fi]) I.raise("ValueError", "strptime: tekst '" + s + "' nie pasuje do formatu '" + f + "'");
            si++;
            continue;
        }
        char c = f[++fi];
        int idx = c == 'Y' ? 0 : c == 'm' ? 1 : c == 'd' ? 2 : c == 'H' ? 3 : c == 'M' ? 4 : c == 'S' ? 5 : c == 'f' ? 6 : -1;
        if (idx < 0) I.raise("ValueError", std::string("strptime: nieobsługiwany kod %") + c);
        size_t maxd = c == 'Y' ? 4 : c == 'f' ? 6 : 2, st = si;
        while (si < s.size() && si - st < maxd && std::isdigit((unsigned char)s[si])) si++;
        if (si == st) I.raise("ValueError", "strptime: tekst '" + s + "' nie pasuje do formatu '" + f + "'");
        vals[idx] = std::strtoll(s.substr(st, si - st).c_str(), nullptr, 10);
    }
    if (si != s.size()) I.raise("ValueError", "strptime: nadmiarowy tekst w '" + s + "'");
    Args b;
    for (auto v : vals) b.pos.push_back(Value::integer(v));
    return dtCtor(I, self, b);
}

Value tdTotal(Interp&, Value self, Args&) { return Value::flt((double)tdMicros(self) / 1e6); }
Value tdAdd(Interp& I, Value self, Args& a) {
    const Value& o = a.pos[0];
    if (isKind(o, Kind::Instance) && as<InstanceObj>(o)->cls == g_tdCls) return makeTd(I, tdMicros(self) + tdMicros(o));
    if (isKind(o, Kind::Instance) && (as<InstanceObj>(o)->cls == g_dtCls || as<InstanceObj>(o)->cls == g_dateCls)) {
        Value r = makeDt(I, dtMicros(o) + tdMicros(self), as<InstanceObj>(o)->cls == g_dateCls);
        if (isInstOf(r, g_dtCls)) F(r, "tzinfo") = tzOf(o);
        return r;
    }
    I.raise("TypeError", "timedelta: nieobsługiwany argument '" + I.typeName(o) + "'");
}
Value tdSub(Interp& I, Value self, Args& a) {
    if (!sameKind(self, a.pos[0])) I.raise("TypeError", "timedelta: odjąć można tylko timedelta");
    return makeTd(I, tdMicros(self) - tdMicros(a.pos[0]));
}
Value tdMul(Interp& I, Value self, Args& a) {
    if (!a.pos[0].isNum()) I.raise("TypeError", "timedelta: mnożenie tylko przez liczbę");
    return makeTd(I, (int64_t)std::llround((double)tdMicros(self) * a.pos[0].num()));
}
Value tdDiv(Interp& I, Value self, Args& a) {
    const Value& o = a.pos[0];
    if (sameKind(self, o)) {
        if (tdMicros(o) == 0) I.raise("ZeroDivisionError", "dzielenie przez zero");
        return Value::flt((double)tdMicros(self) / (double)tdMicros(o));
    }
    if (!o.isNum() || o.num() == 0) I.raise("ZeroDivisionError", "dzielenie przez zero");
    return makeTd(I, (int64_t)std::llround((double)tdMicros(self) / o.num()));
}
Value tdNeg(Interp& I, Value self, Args&) { return makeTd(I, -tdMicros(self)); }
Value tdEq(Interp&, Value self, Args& a) { return Value::boolean(sameKind(self, a.pos[0]) && tdMicros(self) == tdMicros(a.pos[0])); }
Value tdLt(Interp& I, Value self, Args& a) {
    if (!sameKind(self, a.pos[0])) I.raise("TypeError", "nie można porównać timedelta z '" + I.typeName(a.pos[0]) + "'");
    return Value::boolean(tdMicros(self) < tdMicros(a.pos[0]));
}
Value tdHash(Interp&, Value self, Args&) { return Value::integer(tdMicros(self)); }
Value tdStr(Interp&, Value self, Args&) {
    int64_t days = F(self, "days").i, s = F(self, "seconds").i, us = F(self, "microseconds").i;
    char b[64];
    std::snprintf(b, sizeof b, "%lld:%02lld:%02lld", (long long)(s / 3600), (long long)(s / 60 % 60), (long long)(s % 60));
    std::string r = b;
    if (us) { std::snprintf(b, sizeof b, ".%06lld", (long long)us); r += b; }
    if (days) r = std::to_string(days) + (days == 1 || days == -1 ? " day, " : " days, ") + r;
    return mkStr(r);
}

// ======================================================================= os, os.path, shutil, glob
void fsErr(Interp& I, const std::error_code& ec, const std::string& path) {
    if (!ec) return;
    std::string m = ec.message() + ": '" + path + "'";
    if (ec == std::errc::no_such_file_or_directory) I.raise("FileNotFoundError", m);
    if (ec == std::errc::file_exists) I.raise("FileExistsError", m);
    if (ec == std::errc::permission_denied) I.raise("PermissionError", m);
    if (ec == std::errc::not_a_directory) I.raise("NotADirectoryError", m);
    if (ec == std::errc::is_a_directory) I.raise("IsADirectoryError", m);
    I.raise("OSError", m);
}
std::string pathArg(Interp& I, const Args& a, size_t i, const char* fnName) {
    const Value& v = a.pos.at(i);
    if (isKind(v, Kind::Str)) return as<StrObj>(v)->s;
    I.raise("TypeError", std::string(fnName) + "(): ścieżka musi być tekstem");
}
Value osGetcwd(Interp& I, Value, Args&) { std::error_code ec; auto p = fs::current_path(ec); fsErr(I, ec, "."); return mkStr(S(p)); }
Value osChdir(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "chdir"); std::error_code ec; fs::current_path(P(pathArg(I, a, 0, "chdir")), ec); fsErr(I, ec, pathArg(I, a, 0, "chdir")); return Value(); }
Value osListdir(Interp& I, Value, Args& a) {
    std::string p = a.pos.empty() ? "." : pathArg(I, a, 0, "listdir");
    std::error_code ec;
    std::vector<std::string> names;
    for (auto it = fs::directory_iterator(P(p), ec); !ec && it != fs::directory_iterator(); it.increment(ec)) names.push_back(S(it->path().filename()));
    fsErr(I, ec, p);
    std::sort(names.begin(), names.end());
    std::vector<Value> out;
    for (auto& n : names) out.push_back(mkStr(n));
    return mkList(out);
}
Value osMkdir(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "mkdir");
    std::string p = pathArg(I, a, 0, "mkdir");
    std::error_code ec;
    if (fs::exists(P(p), ec)) I.raise("FileExistsError", "katalog już istnieje: '" + p + "'");
    fs::create_directory(P(p), ec);
    fsErr(I, ec, p);
    return Value();
}
Value osMakedirs(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "makedirs");
    std::string p = pathArg(I, a, 0, "makedirs");
    bool existOk = I.truthy(argOrKw(a, 1, "exist_ok", Value::boolean(false)));
    std::error_code ec;
    if (fs::exists(P(p), ec) && !existOk) I.raise("FileExistsError", "katalog już istnieje: '" + p + "'");
    fs::create_directories(P(p), ec);
    fsErr(I, ec, p);
    return Value();
}
Value osRemove(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "remove");
    std::string p = pathArg(I, a, 0, "remove");
    std::error_code ec;
    if (fs::is_directory(P(p), ec)) I.raise("IsADirectoryError", "to jest katalog: '" + p + "' (użyj rmdir lub shutil.rmtree)");
    if (!fs::remove(P(p), ec) && !ec) I.raise("FileNotFoundError", "brak pliku: '" + p + "'");
    fsErr(I, ec, p);
    return Value();
}
Value osRmdir(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "rmdir");
    std::string p = pathArg(I, a, 0, "rmdir");
    std::error_code ec;
    if (!fs::is_directory(P(p), ec)) I.raise("NotADirectoryError", "to nie jest katalog: '" + p + "'");
    fs::remove(P(p), ec);
    fsErr(I, ec, p);
    return Value();
}
Value osRename(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "rename");
    std::error_code ec;
    fs::rename(P(pathArg(I, a, 0, "rename")), P(pathArg(I, a, 1, "rename")), ec);
    fsErr(I, ec, pathArg(I, a, 0, "rename"));
    return Value();
}
Value osGetenv2(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "getenv");
    const char* v = std::getenv(argStr(I, a, 0, "getenv").c_str());
    if (!v) return a.pos.size() > 1 ? a.pos[1] : Value();
    return mkStr(v);
}
Value osSetenv(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "putenv");
#ifdef _WIN32
    _putenv_s(argStr(I, a, 0, "putenv").c_str(), argStr(I, a, 1, "putenv").c_str());
#else
    setenv(argStr(I, a, 0, "putenv").c_str(), argStr(I, a, 1, "putenv").c_str(), 1);
#endif
    return Value();
}
Value osSystem(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "system");
    std::fflush(stdout);
    return Value::integer(std::system(argStr(I, a, 0, "system").c_str()));
}
Value osCpuCount(Interp&, Value, Args&) { return Value::integer((int64_t)std::max(1u, std::thread::hardware_concurrency())); }
Value osWalk(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "walk");
    std::string root = pathArg(I, a, 0, "walk");
    std::vector<Value> out;
    std::function<void(const fs::path&)> rec = [&](const fs::path& dir) {
        std::error_code ec;
        std::vector<std::string> dirs, files;
        for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::string n = S(it->path().filename());
            (it->is_directory(ec) ? dirs : files).push_back(n);
        }
        std::sort(dirs.begin(), dirs.end());
        std::sort(files.begin(), files.end());
        std::vector<Value> dv, fv;
        for (auto& d : dirs) dv.push_back(mkStr(d));
        for (auto& f : files) fv.push_back(mkStr(f));
        out.push_back(mkTuple({mkStr(S(dir)), mkList(dv), mkList(fv)}));
        for (auto& d : dirs) rec(dir / P(d));
    };
    rec(P(root));
    return mkList(out);
}
// os.path
Value opJoin(Interp& I, Value, Args& a) {
    if (a.pos.empty()) I.raise("TypeError", "join() wymaga argumentów");
    fs::path p = P(pathArg(I, a, 0, "join"));
    for (size_t i = 1; i < a.pos.size(); i++) p /= P(pathArg(I, a, i, "join"));
    return mkStr(S(p));
}
Value opExists(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "exists"); std::error_code ec; return Value::boolean(fs::exists(P(pathArg(I, a, 0, "exists")), ec)); }
Value opIsfile(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "isfile"); std::error_code ec; return Value::boolean(fs::is_regular_file(P(pathArg(I, a, 0, "isfile")), ec)); }
Value opIsdir(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "isdir"); std::error_code ec; return Value::boolean(fs::is_directory(P(pathArg(I, a, 0, "isdir")), ec)); }
Value opBasename(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "basename");
    std::string p = pathArg(I, a, 0, "basename");
    size_t s = p.find_last_of("/\\");
    return mkStr(s == std::string::npos ? p : p.substr(s + 1));
}
Value opDirname(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "dirname");
    std::string p = pathArg(I, a, 0, "dirname");
    size_t s = p.find_last_of("/\\");
    return mkStr(s == std::string::npos ? "" : p.substr(0, s));
}
Value opSplitext(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "splitext");
    std::string p = pathArg(I, a, 0, "splitext");
    size_t s = p.find_last_of("/\\"), d = p.rfind('.');
    if (d == std::string::npos || (s != std::string::npos && d < s) || d == (s == std::string::npos ? 0 : s + 1))
        return mkTuple({mkStr(p), mkStr("")});
    return mkTuple({mkStr(p.substr(0, d)), mkStr(p.substr(d))});
}
Value opAbspath(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "abspath"); std::error_code ec; return mkStr(S(fs::absolute(P(pathArg(I, a, 0, "abspath")), ec).lexically_normal())); }
Value opGetsize(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "getsize");
    std::error_code ec;
    auto n = fs::file_size(P(pathArg(I, a, 0, "getsize")), ec);
    fsErr(I, ec, pathArg(I, a, 0, "getsize"));
    return Value::integer((int64_t)n);
}
} // namespace

// czas pliku -> sekundy od 1970 (przesunięcie między zegarami liczone raz, więc wyniki się nie wahają)
double fileTimeSeconds(const std::filesystem::file_time_type& t) {
    namespace fs = std::filesystem;
    static const auto off = fs::file_time_type::clock::now().time_since_epoch() -
                            std::chrono::duration_cast<fs::file_time_type::duration>(std::chrono::system_clock::now().time_since_epoch());
    return (double)std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch() - off).count() / 1e6;
}

namespace {

Value opGetmtime(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "getmtime");
    std::error_code ec;
    auto t = fs::last_write_time(P(pathArg(I, a, 0, "getmtime")), ec);
    fsErr(I, ec, pathArg(I, a, 0, "getmtime"));
    return Value::flt(fileTimeSeconds(t));
}
// shutil
Value shCopy(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "copy");
    fs::path src = P(pathArg(I, a, 0, "copy")), dst = P(pathArg(I, a, 1, "copy"));
    std::error_code ec;
    if (fs::is_directory(dst, ec)) dst /= src.filename();
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    fsErr(I, ec, pathArg(I, a, 0, "copy"));
    return mkStr(S(dst));
}
Value shCopytree(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "copytree");
    std::error_code ec;
    fs::copy(P(pathArg(I, a, 0, "copytree")), P(pathArg(I, a, 1, "copytree")), fs::copy_options::recursive, ec);
    fsErr(I, ec, pathArg(I, a, 0, "copytree"));
    return a.pos[1];
}
Value shRmtree(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "rmtree");
    std::error_code ec;
    if (!fs::exists(P(pathArg(I, a, 0, "rmtree")), ec)) I.raise("FileNotFoundError", "brak katalogu: '" + pathArg(I, a, 0, "rmtree") + "'");
    fs::remove_all(P(pathArg(I, a, 0, "rmtree")), ec);
    fsErr(I, ec, pathArg(I, a, 0, "rmtree"));
    return Value();
}
Value shMove(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "move");
    fs::path src = P(pathArg(I, a, 0, "move")), dst = P(pathArg(I, a, 1, "move"));
    std::error_code ec;
    if (fs::is_directory(dst, ec)) dst /= src.filename();
    fs::rename(src, dst, ec);
    if (ec) {   // inny dysk: kopiuj i usuń
        ec.clear();
        fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        fsErr(I, ec, S(src));
        fs::remove_all(src, ec);
    }
    return mkStr(S(dst));
}
Value shWhich(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "which");
    std::string name = argStr(I, a, 0, "which");
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv) return Value();
#ifdef _WIN32
    char sep = ';';
    std::vector<std::string> exts = {"", ".exe", ".bat", ".cmd", ".com"};
#else
    char sep = ':';
    std::vector<std::string> exts = {""};
#endif
    std::string ps = pathEnv;
    size_t st = 0;
    for (;;) {
        size_t e = ps.find(sep, st);
        std::string dir = ps.substr(st, e == std::string::npos ? std::string::npos : e - st);
        for (auto& x : exts) {
            std::error_code ec;
            fs::path cand = P(dir) / P(name + x);
            if (!dir.empty() && fs::is_regular_file(cand, ec)) return mkStr(S(cand));
        }
        if (e == std::string::npos) break;
        st = e + 1;
    }
    return Value();
}
// glob: * ? [abc] w nazwach, ** = dowolne zagnieżdżenie katalogów (recursive = true)
bool wildMatch(const std::string& pat, const std::string& s) {
    size_t p = 0, i = 0, star = std::string::npos, mark = 0;
    while (i < s.size()) {
        if (p < pat.size() && pat[p] == '[') {
            size_t e = pat.find(']', p + 1);
            if (e != std::string::npos) {
                bool neg = p + 1 < e && (pat[p + 1] == '!' || pat[p + 1] == '^');
                bool hit = false;
                for (size_t k = p + 1 + (neg ? 1 : 0); k < e; k++) {
                    if (k + 2 < e && pat[k + 1] == '-') { if (s[i] >= pat[k] && s[i] <= pat[k + 2]) hit = true; k += 2; }
                    else if (pat[k] == s[i]) hit = true;
                }
                if (hit != neg) { p = e + 1; i++; continue; }
            }
        } else if (p < pat.size() && (pat[p] == '?' || pat[p] == s[i])) { p++; i++; continue; }
        if (p < pat.size() && pat[p] == '*') { star = p++; mark = i; continue; }
        if (star != std::string::npos) { p = star + 1; i = ++mark; continue; }
        return false;
    }
    while (p < pat.size() && pat[p] == '*') p++;
    return p == pat.size();
}

// fnmatch: dopasowanie nazwy do wzorca (* ? [abc] [!abc]); fnmatch ignoruje wielkość liter na Windows (jak w Pythonie)
Value fnmatchImpl(Interp& I, Args& a, bool fold, const char* fname) {
    argCount(I, a, 2, 2, fname);
    std::string n = argStr(I, a, 0, fname), p = argStr(I, a, 1, fname);
#ifdef _WIN32
    if (fold) { n = strLower(n); p = strLower(p); for (auto& c : n) if (c == '\\') c = '/'; for (auto& c : p) if (c == '\\') c = '/'; }
#else
    (void)fold;
#endif
    return Value::boolean(wildMatch(p, n));
}
Value fnmatchFn(Interp& I, Value, Args& a) { return fnmatchImpl(I, a, true, "fnmatch"); }
Value fnmatchCaseFn(Interp& I, Value, Args& a) { return fnmatchImpl(I, a, false, "fnmatchcase"); }
Value fnmatchFilter(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "filter");
    std::string p = argStr(I, a, 1, "filter");
    std::vector<Value> out;
    for (auto& v : I.toVector(a.pos[0])) {
        Args b;
        b.pos.push_back(v);
        b.pos.push_back(mkStr(p));
        if (I.truthy(fnmatchImpl(I, b, true, "filter"))) out.push_back(v);
    }
    return mkList(out);
}
Value globGlob(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "glob");
    std::string pat = argStr(I, a, 0, "glob");
    bool recursive = I.truthy(argOrKw(a, 1, "recursive", Value::boolean(false)));
    for (auto& c : pat) if (c == '\\') c = '/';
    std::vector<std::string> parts;
    size_t st = 0;
    for (;;) {
        size_t e = pat.find('/', st);
        parts.push_back(pat.substr(st, e == std::string::npos ? std::string::npos : e - st));
        if (e == std::string::npos) break;
        st = e + 1;
    }
    std::vector<std::string> cur;
    size_t first = 0;
    if (!parts.empty() && parts[0].empty()) { cur.push_back("/"); first = 1; }   // ścieżka bezwzględna (POSIX)
    else if (!parts.empty() && parts[0].size() == 2 && parts[0][1] == ':') { cur.push_back(parts[0] + "/"); first = 1; }
    else cur.push_back("");
    auto hasWild = [](const std::string& s) { return s.find_first_of("*?[") != std::string::npos; };
    for (size_t k = first; k < parts.size(); k++) {
        const std::string& part = parts[k];
        bool last = k + 1 == parts.size();
        std::vector<std::string> next;
        for (auto& base : cur) {
            fs::path bp = P(base.empty() ? "." : base);
            std::error_code ec;
            if (part == "**" && recursive) {
                next.push_back(base);
                for (auto it = fs::recursive_directory_iterator(bp, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                    if (!it->is_directory(ec) && !last) continue;
                    std::string rel = S(fs::relative(it->path(), bp, ec));
                    for (auto& c : rel) if (c == '\\') c = '/';
                    next.push_back(base + rel + (last ? "" : "/"));
                }
                continue;
            }
            if (!hasWild(part)) {
                std::string cand = base + part;
                if (fs::exists(P(cand), ec)) next.push_back(last ? cand : cand + "/");
                continue;
            }
            std::vector<std::string> names;
            for (auto it = fs::directory_iterator(bp, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
                std::string n = S(it->path().filename());
                if (n[0] == '.' && part[0] != '.') continue;
                if (!wildMatch(part, n)) continue;
                if (!last && !it->is_directory(ec)) continue;
                names.push_back(n);
            }
            std::sort(names.begin(), names.end());
            for (auto& n : names) next.push_back(base + n + (last ? "" : "/"));
        }
        cur.swap(next);
    }
    std::vector<Value> out;
    for (auto& c : cur) {
        std::string r = c;
        if (r.size() > 1 && r.back() == '/') r.pop_back();
        if (!r.empty()) out.push_back(mkStr(r));
    }
    return mkList(out);
}

// ======================================================================= base64
const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
std::string b64enc(const std::string& in, bool url) {
    std::string out;
    size_t i = 0;
    while (i + 2 < in.size()) {
        uint32_t n = ((unsigned char)in[i] << 16) | ((unsigned char)in[i + 1] << 8) | (unsigned char)in[i + 2];
        for (int k = 3; k >= 0; k--) out += kB64[(n >> (6 * k)) & 63];
        i += 3;
    }
    if (i < in.size()) {
        uint32_t n = (unsigned char)in[i] << 16;
        if (i + 1 < in.size()) n |= (unsigned char)in[i + 1] << 8;
        out += kB64[(n >> 18) & 63];
        out += kB64[(n >> 12) & 63];
        out += i + 1 < in.size() ? kB64[(n >> 6) & 63] : '=';
        out += '=';
    }
    if (url) for (auto& c : out) { if (c == '+') c = '-'; else if (c == '/') c = '_'; }
    return out;
}
std::string b64dec(Interp& I, const std::string& in) {
    std::string out;
    uint32_t buf = 0;
    int bits = 0;
    for (char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63;
        else if (c == '=' || std::isspace((unsigned char)c)) continue;
        else I.raise("ValueError", "base64: niepoprawny znak '" + std::string(1, c) + "'");
        buf = (buf << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) { bits -= 8; out += (char)((buf >> bits) & 255); }
    }
    return out;
}
Value b64Encode(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "b64encode"); return mkBytes(b64enc(dataOf(I, a.pos[0], "b64encode"), false)); }
Value b64Decode(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "b64decode"); return mkBytes(b64dec(I, dataOf(I, a.pos[0], "b64decode"))); }
Value b64UrlEncode(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "urlsafe_b64encode"); return mkBytes(b64enc(dataOf(I, a.pos[0], "urlsafe_b64encode"), true)); }

// ======================================================================= hashlib (MD5, SHA-1, SHA-256)
std::string md5(const std::string& msg) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af,
        0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
        0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97,
        0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                              4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe, h3 = 0x10325476;
    std::string m = msg;
    uint64_t bitLen = (uint64_t)msg.size() * 8;
    m += (char)0x80;
    while (m.size() % 64 != 56) m += (char)0;
    for (int i = 0; i < 8; i++) m += (char)((bitLen >> (8 * i)) & 255);
    auto rotl = [](uint32_t x, int c) { return (x << c) | (x >> (32 - c)); };
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)(unsigned char)m[off + i * 4] | ((uint32_t)(unsigned char)m[off + i * 4 + 1] << 8) |
                   ((uint32_t)(unsigned char)m[off + i * 4 + 2] << 16) | ((uint32_t)(unsigned char)m[off + i * 4 + 3] << 24);
        uint32_t a = h0, b = h1, c = h2, d = h3;
        for (int i = 0; i < 64; i++) {
            uint32_t f;
            int g;
            if (i < 16) { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
            else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
            else { f = c ^ (b | ~d); g = (7 * i) % 16; }
            uint32_t tmp = d;
            d = c;
            c = b;
            b = b + rotl(a + f + K[i] + w[g], R[i]);
            a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d;
    }
    std::string out;
    for (uint32_t h : {h0, h1, h2, h3}) for (int i = 0; i < 4; i++) out += (char)((h >> (8 * i)) & 255);
    return out;
}
std::string sha1(const std::string& msg) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::string m = msg;
    uint64_t bitLen = (uint64_t)msg.size() * 8;
    m += (char)0x80;
    while (m.size() % 64 != 56) m += (char)0;
    for (int i = 7; i >= 0; i--) m += (char)((bitLen >> (8 * i)) & 255);
    auto rotl = [](uint32_t x, int c) { return (x << c) | (x >> (32 - c)); };
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)(unsigned char)m[off + i * 4] << 24) | ((uint32_t)(unsigned char)m[off + i * 4 + 1] << 16) |
                   ((uint32_t)(unsigned char)m[off + i * 4 + 2] << 8) | (uint32_t)(unsigned char)m[off + i * 4 + 3];
        for (int i = 16; i < 80; i++) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t t = rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::string out;
    for (uint32_t x : h) for (int i = 3; i >= 0; i--) out += (char)((x >> (8 * i)) & 255);
    return out;
}
std::string sha256(const std::string& msg) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
        0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
        0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::string m = msg;
    uint64_t bitLen = (uint64_t)msg.size() * 8;
    m += (char)0x80;
    while (m.size() % 64 != 56) m += (char)0;
    for (int i = 7; i >= 0; i--) m += (char)((bitLen >> (8 * i)) & 255);
    auto rotr = [](uint32_t x, int c) { return (x >> c) | (x << (32 - c)); };
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)(unsigned char)m[off + i * 4] << 24) | ((uint32_t)(unsigned char)m[off + i * 4 + 1] << 16) |
                   ((uint32_t)(unsigned char)m[off + i * 4 + 2] << 8) | (uint32_t)(unsigned char)m[off + i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    std::string out;
    for (uint32_t x : h) for (int i = 3; i >= 0; i--) out += (char)((x >> (8 * i)) & 255);
    return out;
}
ClassObj* g_hashCls = nullptr;
std::string hashCompute(const Value& self) {
    std::string name = as<StrObj>(F(self, "name"))->s, data = as<BytesObj>(F(self, "_data"))->data;
    return name == "md5" ? md5(data) : name == "sha1" ? sha1(data) : sha256(data);
}
Value hDigest(Interp&, Value self, Args&) { return mkBytes(hashCompute(self)); }
Value hHexdigest(Interp&, Value self, Args&) {
    static const char* hx = "0123456789abcdef";
    std::string o;
    for (unsigned char c : hashCompute(self)) { o += hx[c >> 4]; o += hx[c & 15]; }
    return mkStr(o);
}
Value hUpdate(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "update");
    F(self, "_data") = mkBytes(as<BytesObj>(F(self, "_data"))->data + dataOf(I, a.pos[0], "update"));
    return Value();
}
Value makeHash(Interp& I, const std::string& name, const Args& a) {
    Value h = newInst(I, g_hashCls);
    F(h, "name") = mkStr(name);
    F(h, "_data") = mkBytes(a.pos.empty() ? "" : dataOf(I, a.pos[0], name.c_str()));
    F(h, "digest_size") = Value::integer(name == "md5" ? 16 : name == "sha1" ? 20 : 32);
    return h;
}
Value hlMd5(Interp& I, Value, Args& a) { return makeHash(I, "md5", a); }
Value hlSha1(Interp& I, Value, Args& a) { return makeHash(I, "sha1", a); }
Value hlSha256(Interp& I, Value, Args& a) { return makeHash(I, "sha256", a); }
Value hlNew(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "new");
    std::string n = strLower(argStr(I, a, 0, "new"));
    if (n != "md5" && n != "sha1" && n != "sha256") I.raise("ValueError", "hashlib: nieobsługiwany algorytm '" + n + "' (md5, sha1, sha256)");
    Args b;
    if (a.pos.size() > 1) b.pos.push_back(a.pos[1]);
    return makeHash(I, n, b);
}

// ======================================================================= uuid
Value uuid4(Interp&, Value, Args&) {
    static std::mt19937_64 g(std::random_device{}() ^ (uint64_t)nowMicrosUtc());
    uint64_t hi = g(), lo = g();
    hi = (hi & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    lo = (lo & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    char b[40];
    std::snprintf(b, sizeof b, "%08x-%04x-%04x-%04x-%012llx", (unsigned)(hi >> 32), (unsigned)((hi >> 16) & 0xFFFF), (unsigned)(hi & 0xFFFF),
                  (unsigned)(lo >> 48), (unsigned long long)(lo & 0xFFFFFFFFFFFFULL));
    return mkStr(b);
}

// ======================================================================= statistics
std::vector<double> nums(Interp& I, const Value& v, const char* fnName, size_t minN = 1) {
    std::vector<double> out;
    I.iterate(v, [&](const Value& x) {
        if (!x.isNum()) I.raise("TypeError", std::string(fnName) + "(): elementy muszą być liczbami, nie '" + I.typeName(x) + "'");
        out.push_back(x.num());
        return true;
    });
    if (out.size() < minN)
        I.raise("ValueError", std::string(fnName) + "(): " + (minN == 1 ? "pusta sekwencja" : "potrzeba co najmniej " + std::to_string(minN) + " wartości"));
    return out;
}
double meanOf(const std::vector<double>& v) { double s = 0; for (double x : v) s += x; return s / (double)v.size(); }
double varOf(const std::vector<double>& v, bool sample) {
    double m = meanOf(v), s = 0;
    for (double x : v) s += (x - m) * (x - m);
    return s / (double)(v.size() - (sample ? 1 : 0));
}
Value stMean(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "mean");
    bool allInt = true;
    I.iterate(a.pos[0], [&](const Value& x) { if (!x.isInt()) allInt = false; return true; });
    double m = meanOf(nums(I, a.pos[0], "mean"));
    if (allInt && m == std::floor(m) && std::fabs(m) < 9e15) return Value::integer((int64_t)m);
    return Value::flt(m);
}
Value stFmean(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "fmean"); return Value::flt(meanOf(nums(I, a.pos[0], "fmean"))); }
Value stMedian(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "median");
    auto v = nums(I, a.pos[0], "median");
    std::sort(v.begin(), v.end());
    size_t n = v.size();
    return Value::flt(n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2);
}
Value stMode(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "mode");
    std::vector<Value> items = I.toVector(a.pos[0]);
    if (items.empty()) I.raise("ValueError", "mode(): pusta sekwencja");
    Value counts = mkDict();
    auto* d = as<DictObj>(counts);
    Value best;
    int64_t bestN = 0;
    for (auto& x : items) {
        Value* c = d->find(x);
        int64_t n = c ? c->i + 1 : 1;
        d->set(x, Value::integer(n));
        if (n > bestN) { bestN = n; best = x; }
    }
    return best;
}
Value stVariance(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "variance"); return Value::flt(varOf(nums(I, a.pos[0], "variance", 2), true)); }
Value stPvariance(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "pvariance"); return Value::flt(varOf(nums(I, a.pos[0], "pvariance"), false)); }
Value stStdev(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "stdev"); return Value::flt(std::sqrt(varOf(nums(I, a.pos[0], "stdev", 2), true))); }
Value stPstdev(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "pstdev"); return Value::flt(std::sqrt(varOf(nums(I, a.pos[0], "pstdev"), false))); }
Value stQuantiles(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "quantiles");
    auto v = nums(I, a.pos[0], "quantiles", 2);
    int64_t n = argOrKw(a, 1, "n", Value::integer(4)).i;
    if (n < 1) I.raise("ValueError", "quantiles(): n musi być >= 1");
    std::sort(v.begin(), v.end());
    std::vector<Value> out;
    double m = (double)v.size();
    for (int64_t k = 1; k < n; k++) {   // metoda 'exclusive' jak w Pythonie
        double pos = (double)k * (m + 1) / (double)n - 1;
        int64_t j = (int64_t)std::floor(pos);
        double delta = pos - (double)j;
        j = std::clamp<int64_t>(j, 0, (int64_t)v.size() - 1);
        int64_t j1 = std::min<int64_t>(j + 1, (int64_t)v.size() - 1);
        out.push_back(Value::flt(v[(size_t)j] + (v[(size_t)j1] - v[(size_t)j]) * delta));
    }
    return mkList(out);
}
Value stCovariance(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "covariance");
    auto x = nums(I, a.pos[0], "covariance", 2), y = nums(I, a.pos[1], "covariance", 2);
    if (x.size() != y.size()) I.raise("ValueError", "covariance(): sekwencje muszą mieć równą długość");
    double mx = meanOf(x), my = meanOf(y), s = 0;
    for (size_t i = 0; i < x.size(); i++) s += (x[i] - mx) * (y[i] - my);
    return Value::flt(s / (double)(x.size() - 1));
}
Value stCorrelation(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "correlation");
    auto x = nums(I, a.pos[0], "correlation", 2), y = nums(I, a.pos[1], "correlation", 2);
    if (x.size() != y.size()) I.raise("ValueError", "correlation(): sekwencje muszą mieć równą długość");
    double mx = meanOf(x), my = meanOf(y), sxy = 0, sxx = 0, syy = 0;
    for (size_t i = 0; i < x.size(); i++) { sxy += (x[i] - mx) * (y[i] - my); sxx += (x[i] - mx) * (x[i] - mx); syy += (y[i] - my) * (y[i] - my); }
    if (sxx == 0 || syy == 0) I.raise("ValueError", "correlation(): jedna z sekwencji jest stała");
    return Value::flt(sxy / std::sqrt(sxx * syy));
}
Value stLinreg(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "linear_regression");
    auto x = nums(I, a.pos[0], "linear_regression", 2), y = nums(I, a.pos[1], "linear_regression", 2);
    if (x.size() != y.size()) I.raise("ValueError", "linear_regression(): sekwencje muszą mieć równą długość");
    double mx = meanOf(x), my = meanOf(y), sxy = 0, sxx = 0;
    for (size_t i = 0; i < x.size(); i++) { sxy += (x[i] - mx) * (y[i] - my); sxx += (x[i] - mx) * (x[i] - mx); }
    if (sxx == 0) I.raise("ValueError", "linear_regression(): x jest stałe");
    double slope = sxy / sxx;
    auto t = makeObj<TupleObj>();
    t->items = {Value::flt(slope), Value::flt(my - slope * mx)};
    t->names = {intern("slope"), intern("intercept")};
    return Value::obj(t);
}

// ======================================================================= csv
std::vector<Value> csvParse(Interp& I, const std::string& text, char delim, char quote) {
    std::vector<Value> rows;
    std::vector<Value> row;
    std::string field;
    bool inQ = false, any = false;
    for (size_t i = 0; i < text.size(); i++) {
        char c = text[i];
        if (inQ) {
            if (c == quote) {
                if (i + 1 < text.size() && text[i + 1] == quote) { field += quote; i++; }
                else inQ = false;
            } else field += c;
            continue;
        }
        if (c == quote) { inQ = true; any = true; continue; }
        if (c == delim) { row.push_back(mkStr(field)); field.clear(); any = true; continue; }
        if (c == '\r') continue;
        if (c == '\n') {
            if (any || !field.empty() || !row.empty()) { row.push_back(mkStr(field)); rows.push_back(mkList(row)); }
            row.clear();
            field.clear();
            any = false;
            continue;
        }
        field += c;
        any = true;
    }
    if (inQ) I.raise("ValueError", "csv: niezamknięty cudzysłów");
    if (any || !field.empty() || !row.empty()) { row.push_back(mkStr(field)); rows.push_back(mkList(row)); }
    return rows;
}
std::string csvSource(Interp& I, const Value& src) {
    if (isKind(src, Kind::Str)) return as<StrObj>(src)->s;
    if (isKind(src, Kind::File)) { Args r; return I.str(I.callMethod(src, intern("read"), r)); }
    std::string all;
    I.iterate(src, [&](const Value& line) {
        std::string l = I.str(line);
        all += l;
        if (l.empty() || l.back() != '\n') all += '\n';
        return true;
    });
    return all;
}
char charOpt(Interp& I, const Args& a, const char* name, char d) {
    Value v = kw(a, name);
    if (v.isNone()) return d;
    std::string s = I.str(v);
    if (s.size() != 1) I.raise("TypeError", std::string("csv: ") + name + " musi być pojedynczym znakiem");
    return s[0];
}
Value csvReader(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "reader");
    return mkList(csvParse(I, csvSource(I, a.pos[0]), charOpt(I, a, "delimiter", ','), charOpt(I, a, "quotechar", '"')));
}
Value csvDictReader(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "DictReader");
    auto rows = csvParse(I, csvSource(I, a.pos[0]), charOpt(I, a, "delimiter", ','), charOpt(I, a, "quotechar", '"'));
    std::vector<Value> out;
    if (rows.empty()) return mkList(out);
    Value fieldnames = kw(a, "fieldnames");
    size_t start = 0;
    std::vector<Value> header;
    if (fieldnames.isNone()) { header = as<ListObj>(rows[0])->items; start = 1; }
    else header = I.toVector(fieldnames);
    for (size_t r = start; r < rows.size(); r++) {
        Value d = mkDict();
        auto& cells = as<ListObj>(rows[r])->items;
        for (size_t c = 0; c < header.size(); c++) as<DictObj>(d)->set(header[c], c < cells.size() ? cells[c] : Value());
        out.push_back(d);
    }
    return mkList(out);
}
std::string csvFormatRows(Interp& I, const Value& rows, char delim, char quote) {
    std::string out;
    I.iterate(rows, [&](const Value& row) {
        bool first = true;
        std::vector<Value> cells;
        if (isKind(row, Kind::Dict)) as<DictObj>(row)->each([&](const Value&, const Value& v) { cells.push_back(v); });
        else cells = I.toVector(row);
        for (auto& c : cells) {
            if (!first) out += delim;
            first = false;
            std::string s = c.isNone() ? "" : I.str(c);
            bool needQ = s.find(delim) != std::string::npos || s.find(quote) != std::string::npos || s.find('\n') != std::string::npos ||
                         s.find('\r') != std::string::npos;
            if (needQ) {
                out += quote;
                for (char ch : s) { if (ch == quote) out += quote; out += ch; }
                out += quote;
            } else out += s;
        }
        out += "\r\n";
        return true;
    });
    return out;
}
Value csvFormat(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "format");
    return mkStr(csvFormatRows(I, a.pos[0], charOpt(I, a, "delimiter", ','), charOpt(I, a, "quotechar", '"')));
}
Value csvWriterows(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "writerows");
    Args w;
    w.pos.push_back(mkStr(csvFormatRows(I, a.pos[1], charOpt(I, a, "delimiter", ','), charOpt(I, a, "quotechar", '"'))));
    return I.callMethod(a.pos[0], intern("write"), w);
}

// ======================================================================= subprocess
ClassObj* g_procCls = nullptr;
std::string quoteArg(const std::string& s) {
    if (!s.empty() && s.find_first_of(" \t\"&|<>^") == std::string::npos) return s;
    std::string o = "\"";
    for (char c : s) { if (c == '"') o += "\\\""; else o += c; }
    return o + "\"";
}
Value spRun(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "run");
    std::string cmd;
    if (isKind(a.pos[0], Kind::Str)) cmd = as<StrObj>(a.pos[0])->s;
    else {
        bool first = true;
        I.iterate(a.pos[0], [&](const Value& x) { if (!first) cmd += ' '; first = false; cmd += quoteArg(I.str(x)); return true; });
    }
    Value cwd = kw(a, "cwd");
    if (!cwd.isNone()) {
#ifdef _WIN32
        cmd = "cd /d " + quoteArg(I.str(cwd)) + " && " + cmd;
#else
        cmd = "cd " + quoteArg(I.str(cwd)) + " && " + cmd;
#endif
    }
    bool capture = I.truthy(kw(a, "capture_output", Value::boolean(true)));
    std::error_code ec;
    std::string errFile = S(fs::temp_directory_path(ec) / P("axiom_stderr_" + std::to_string(nowMicrosUtc()) + ".txt"));
    std::string full = capture ? "(" + cmd + ") 2>" + quoteArg(errFile) : cmd;
    std::fflush(stdout);
    std::string out;
#ifdef _WIN32
    int wn = MultiByteToWideChar(CP_UTF8, 0, full.c_str(), -1, nullptr, 0);
    std::wstring wcmd((size_t)wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, full.c_str(), -1, &wcmd[0], wn);
    std::FILE* p = capture ? _wpopen(wcmd.c_str(), L"rb") : nullptr;
    int code = 0;
    if (!capture) code = _wsystem(wcmd.c_str());
#else
    std::FILE* p = capture ? popen(full.c_str(), "r") : nullptr;
    int code = 0;
    if (!capture) code = std::system(full.c_str());
#endif
    if (capture) {
        if (!p) I.raise("OSError", "subprocess: nie można uruchomić '" + cmd + "'");
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
#ifdef _WIN32
        code = _pclose(p);
#else
        int st = pclose(p);
        code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
    }
    std::string err;
    if (capture) { readAllFileForStdlib(errFile, err); fs::remove(P(errFile), ec); }
    auto norm = [](std::string s) { std::string o; for (size_t i = 0; i < s.size(); i++) if (!(s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n')) o += s[i]; return o; };
    Value r = newInst(I, g_procCls);
    F(r, "args") = a.pos[0];
    F(r, "returncode") = Value::integer(code);
    F(r, "stdout") = capture ? mkStr(norm(out)) : Value();
    F(r, "stderr") = capture ? mkStr(norm(err)) : Value();
    if (I.truthy(kw(a, "check", Value::boolean(false))) && code != 0)
        I.raise("RuntimeError", "subprocess: polecenie '" + cmd + "' zakończyło się kodem " + std::to_string(code) + (err.empty() ? "" : ": " + norm(err)));
    return r;
}
Value procRepr(Interp& I, Value self, Args&) {
    return mkStr("CompletedProcess(args=" + I.repr(F(self, "args")) + ", returncode=" + I.repr(F(self, "returncode")) + ")");
}

// ======================================================================= itertools, functools
Value itProduct(Interp& I, Value, Args& a) {
    int64_t repeat = kw(a, "repeat", Value::integer(1)).i;
    std::vector<std::vector<Value>> pools;
    for (int64_t r = 0; r < repeat; r++) for (auto& p : a.pos) pools.push_back(I.toVector(p));
    std::vector<Value> out;
    std::vector<Value> cur;
    std::function<void(size_t)> rec = [&](size_t k) {
        if (k == pools.size()) { out.push_back(mkTuple(cur)); return; }
        for (auto& x : pools[k]) { cur.push_back(x); rec(k + 1); cur.pop_back(); }
    };
    rec(0);
    return mkList(out);
}
Value itPermutations(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "permutations");
    auto pool = I.toVector(a.pos[0]);
    size_t r = a.pos.size() > 1 && !a.pos[1].isNone() ? (size_t)argInt(I, a, 1, "permutations") : pool.size();
    std::vector<Value> out, cur;
    std::vector<bool> used(pool.size(), false);
    std::function<void()> rec = [&]() {
        if (cur.size() == r) { out.push_back(mkTuple(cur)); return; }
        for (size_t i = 0; i < pool.size(); i++) {
            if (used[i]) continue;
            used[i] = true; cur.push_back(pool[i]); rec(); cur.pop_back(); used[i] = false;
        }
    };
    if (r <= pool.size()) rec();
    return mkList(out);
}
Value combImpl(Interp& I, Args& a, bool repl, const char* nm) {
    argCount(I, a, 2, 2, nm);
    auto pool = I.toVector(a.pos[0]);
    size_t r = (size_t)argInt(I, a, 1, nm);
    std::vector<Value> out, cur;
    std::function<void(size_t)> rec = [&](size_t start) {
        if (cur.size() == r) { out.push_back(mkTuple(cur)); return; }
        for (size_t i = start; i < pool.size(); i++) { cur.push_back(pool[i]); rec(repl ? i : i + 1); cur.pop_back(); }
    };
    rec(0);
    return mkList(out);
}
Value itCombinations(Interp& I, Value, Args& a) { return combImpl(I, a, false, "combinations"); }
Value itCombRepl(Interp& I, Value, Args& a) { return combImpl(I, a, true, "combinations_with_replacement"); }
Value itChain(Interp& I, Value, Args& a) {
    std::vector<Value> out;
    for (auto& p : a.pos) I.iterate(p, [&](const Value& x) { out.push_back(x); return true; });
    return mkList(out);
}
Value itAccumulate(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "accumulate");
    auto items = I.toVector(a.pos[0]);
    Value f = a.pos.size() > 1 ? a.pos[1] : kw(a, "func");
    Value init = kw(a, "initial");
    std::vector<Value> out;
    Value acc;
    bool have = false;
    if (!init.isNone()) { acc = init; have = true; out.push_back(acc); }
    for (auto& x : items) {
        if (!have) { acc = x; have = true; }
        else acc = f.isNone() ? I.binop(OP_ADD, acc, x) : I.call2(f, acc, x);
        out.push_back(acc);
    }
    return mkList(out);
}
Value itPairwise(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "pairwise");
    auto items = I.toVector(a.pos[0]);
    std::vector<Value> out;
    for (size_t i = 0; i + 1 < items.size(); i++) out.push_back(mkTuple({items[i], items[i + 1]}));
    return mkList(out);
}
Value itZipLongest(Interp& I, Value, Args& a) {
    Value fill = kw(a, "fillvalue");
    std::vector<std::vector<Value>> cols;
    size_t n = 0;
    for (auto& p : a.pos) { cols.push_back(I.toVector(p)); n = std::max(n, cols.back().size()); }
    std::vector<Value> out;
    for (size_t i = 0; i < n; i++) {
        std::vector<Value> row;
        for (auto& c : cols) row.push_back(i < c.size() ? c[i] : fill);
        out.push_back(mkTuple(row));
    }
    return mkList(out);
}
Value itIslice(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 4, "islice");
    auto items = I.toVector(a.pos[0]);
    int64_t start = 0, stop, step = 1;
    if (a.pos.size() == 2) stop = a.pos[1].isNone() ? (int64_t)items.size() : argInt(I, a, 1, "islice");
    else {
        start = a.pos[1].isNone() ? 0 : argInt(I, a, 1, "islice");
        stop = a.pos[2].isNone() ? (int64_t)items.size() : argInt(I, a, 2, "islice");
        if (a.pos.size() == 4) step = argInt(I, a, 3, "islice");
    }
    if (step <= 0) I.raise("ValueError", "islice(): krok musi być dodatni");
    std::vector<Value> out;
    for (int64_t i = start; i < stop && i < (int64_t)items.size(); i += step) out.push_back(items[(size_t)i]);
    return mkList(out);
}
Value itRepeat(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "repeat");
    int64_t n = argInt(I, a, 1, "repeat");
    return mkList(std::vector<Value>((size_t)std::max<int64_t>(0, n), a.pos[0]));
}
Value itGroupby(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "groupby");
    auto items = I.toVector(a.pos[0]);
    Value key = a.pos.size() > 1 ? a.pos[1] : kw(a, "key");
    std::vector<Value> out;
    Value curKey;
    std::vector<Value> cur;
    bool have = false;
    for (auto& x : items) {
        Value k = key.isNone() ? x : I.call1(key, x);
        if (have && I.equals(k, curKey)) { cur.push_back(x); continue; }
        if (have) out.push_back(mkTuple({curKey, mkList(cur)}));
        curKey = k;
        cur = {x};
        have = true;
    }
    if (have) out.push_back(mkTuple({curKey, mkList(cur)}));
    return mkList(out);
}
Value ftReduce(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "reduce");
    auto items = I.toVector(a.pos[1]);
    size_t i = 0;
    Value acc;
    if (a.pos.size() == 3) acc = a.pos[2];
    else {
        if (items.empty()) I.raise("TypeError", "reduce() pustej sekwencji bez wartości początkowej");
        acc = items[i++];
    }
    for (; i < items.size(); i++) acc = I.call2(a.pos[0], acc, items[i]);
    return acc;
}
Value partialCall(Interp& I, Value self, Args& a) {
    auto* t = as<TupleObj>(self);   // (funkcja, argumenty, słownik nazwanych)
    Args b;
    for (auto& v : as<ListObj>(t->items[1])->items) b.pos.push_back(v);
    for (auto& v : a.pos) b.pos.push_back(v);
    as<DictObj>(t->items[2])->each([&](const Value& k, const Value& v) { b.kw.emplace_back(intern(as<StrObj>(k)->s), v); });
    for (auto& kv : a.kw) b.kw.push_back(kv);
    return I.call(t->items[0], b);
}
Value ftPartial(Interp& I, Value, Args& a) {
    if (a.pos.empty()) I.raise("TypeError", "partial() wymaga funkcji");
    std::vector<Value> rest(a.pos.begin() + 1, a.pos.end());
    Value kwd = mkDict();
    for (auto& kv : a.kw) as<DictObj>(kwd)->set(mkStr(nameOf(kv.first)), kv.second);
    auto b = makeObj<BuiltinObj>("partial", partialCall);
    b->data = mkTuple({a.pos[0], mkList(rest), kwd});
    return Value::obj(b);
}
Value cachedCall(Interp& I, Value self, Args& a) {
    auto* t = as<TupleObj>(self);   // (funkcja, pamięć)
    if (!a.kw.empty()) return I.call(t->items[0], a);
    Value key = mkTuple(a.pos);
    auto* memo = as<DictObj>(t->items[1]);
    try {
        if (Value* v = memo->find(key)) return *v;
    } catch (AxThrow&) {
        return I.call(t->items[0], a);   // argumenty niehaszowalne: bez pamięci
    }
    Value r = I.call(t->items[0], a);
    memo->set(key, r);
    return r;
}
Value ftCache(Interp& I, Value, Args& a) {
    if (a.pos.empty()) {   // @lru_cache(maxsize = ...) — zwracamy dekorator
        return mkBuiltin("cache", [](Interp& I2, Value, Args& b) -> Value { return ftCache(I2, Value(), b); });
    }
    if (!I.isCallable(a.pos[0])) {
        return mkBuiltin("cache", [](Interp& I2, Value, Args& b) -> Value { return ftCache(I2, Value(), b); });
    }
    auto b = makeObj<BuiltinObj>("cached", cachedCall);
    b->data = mkTuple({a.pos[0], mkDict()});
    return Value::obj(b);
}

} // namespace

// ======================================================================= rejestracja
Value stdlibModule(Interp& I, const std::string& name) {
    if (name == "wykres" || name == "pyplot") return plotModule(I);
    if (name == "ffi") return ffiModule(I);
    if (name == "json") {
        return module("json", {{"dumps", fn("dumps", jsonDumpsFn)}, {"loads", fn("loads", jsonLoadsFn)},
                               {"dump", fn("dump", jsonDumpFn)}, {"load", fn("load", jsonLoadFn)}});
    }
    if (name == "re") {
        if (!g_matchCls) {
            g_matchCls = nativeClass(I, "Match", nullptr, {{"group", mGroup}, {"groups", mGroups}, {"groupdict", mGroupdict},
                                                           {"span", mSpan}, {"start", mStart}, {"end", mEnd}, {"__getitem__", mGetitem},
                                                           {"__repr__", mRepr}, {"__bool__", mBool}});
            g_patternCls = nativeClass(I, "Pattern", nullptr, {{"search", pSearch}, {"match", pMatch}, {"fullmatch", pFullmatch},
                                                               {"findall", pFindall}, {"finditer", pFinditer}, {"sub", pSub},
                                                               {"subn", pSubn}, {"split", pSplit}, {"__repr__", pRepr}});
        }
        return module("re", {{"search", fn("search", reSearch)}, {"match", fn("match", reMatch)}, {"fullmatch", fn("fullmatch", reFullmatch)},
                             {"findall", fn("findall", reFindall)}, {"finditer", fn("finditer", reFinditer)}, {"sub", fn("sub", reSub)},
                             {"subn", fn("subn", reSubn)}, {"split", fn("split", reSplit)}, {"escape", fn("escape", reEscape)},
                             {"compile", fn("compile", reCompile)},
                             {"I", Value::integer(RE_I)}, {"IGNORECASE", Value::integer(RE_I)}, {"M", Value::integer(RE_M)},
                             {"MULTILINE", Value::integer(RE_M)}, {"S", Value::integer(RE_S)}, {"DOTALL", Value::integer(RE_S)},
                             {"X", Value::integer(RE_X)}, {"VERBOSE", Value::integer(RE_X)}});
    }
    if (name == "datetime") {
        if (!g_dtCls) {
            std::initializer_list<std::pair<const char*, NativeFn>> common = {};
            (void)common;
            g_dtCls = nativeClass(I, "datetime", dtCtor, {{"strftime", dtStrftime}, {"isoformat", dtIsoformat}, {"timestamp", dtTimestamp},
                                                          {"weekday", dtWeekday}, {"isoweekday", dtIsoweekday}, {"date", dtDate},
                                                          {"replace", dtReplace}, {"__add__", dtAdd}, {"__radd__", dtAdd}, {"__sub__", dtSub},
                                                          {"__eq__", dtEq}, {"__lt__", dtLt}, {"__hash__", dtHash}, {"__str__", dtStr},
                                                          {"__repr__", dtRepr}, {"astimezone", dtAstimezone},
                                                          {"utcoffset", dtUtcoffset}, {"tzname", dtTzname}});
            g_dtCls->attrs[intern("now")] = fn("now", dtNow);
            g_dtCls->attrs[intern("utcnow")] = fn("utcnow", dtUtcnow);
            g_dtCls->attrs[intern("today")] = fn("today", dtNow);
            g_dtCls->attrs[intern("fromtimestamp")] = fn("fromtimestamp", dtFromtimestamp);
            g_dateCls = nativeClass(I, "date", dtCtor, {{"strftime", dtStrftime}, {"isoformat", dtIsoformat}, {"weekday", dtWeekday},
                                                        {"isoweekday", dtIsoweekday}, {"replace", dtReplace}, {"__add__", dtAdd},
                                                        {"__radd__", dtAdd}, {"__sub__", dtSub}, {"__eq__", dtEq}, {"__lt__", dtLt},
                                                        {"__hash__", dtHash}, {"__str__", dtIsoformat}, {"__repr__", dtRepr}});
            g_dateCls->attrs[intern("today")] = fn("today", dateToday);
            g_tdCls = nativeClass(I, "timedelta", tdCtor, {{"total_seconds", tdTotal}, {"__add__", tdAdd}, {"__radd__", tdAdd},
                                                           {"__sub__", tdSub}, {"__mul__", tdMul}, {"__rmul__", tdMul},
                                                           {"__truediv__", tdDiv}, {"__neg__", tdNeg}, {"__eq__", tdEq}, {"__lt__", tdLt},
                                                           {"__hash__", tdHash}, {"__str__", tdStr}, {"__repr__", tdStr}});
            g_tzCls = nativeClass(I, "timezone", tzCtor, {{"utcoffset", tzUtcoffset}, {"tzname", tzTzname}, {"__str__", tzStr},
                                                          {"__repr__", tzRepr}, {"__eq__", tzEq}, {"__hash__", tzHash}});
            g_ziCls = nativeClass(I, "ZoneInfo", ziCtor, {{"utcoffset", tzUtcoffset}, {"tzname", tzTzname}, {"__str__", tzStr},
                                                          {"__repr__", tzRepr}, {"__eq__", tzEq}, {"__hash__", tzHash}});
            Args utcArgs;
            utcArgs.pos.push_back(makeTd(I, 0));
            g_utc = tzCtor(I, Value(), utcArgs);
            g_tzCls->attrs[intern("utc")] = g_utc;
            // fromisoformat / strptime jako funkcje klasy (dostają klasę jako self przez data)
            for (ClassObj* c : {g_dtCls, g_dateCls}) {
                auto fi = makeObj<BuiltinObj>("fromisoformat", [](Interp& I2, Value self, Args& a) -> Value { return dtFromiso(I2, self, a); });
                fi->data = classVal(I, c);
                c->attrs[intern("fromisoformat")] = Value::obj(fi);
                auto sp = makeObj<BuiltinObj>("strptime", [](Interp& I2, Value self, Args& a) -> Value { return dtStrptime(I2, self, a); });
                sp->data = classVal(I, c);
                c->attrs[intern("strptime")] = Value::obj(sp);
            }
        }
        return module("datetime", {{"datetime", classVal(I, g_dtCls)}, {"date", classVal(I, g_dateCls)}, {"timedelta", classVal(I, g_tdCls)},
                                   {"timezone", classVal(I, g_tzCls)}, {"UTC", g_utc}});
    }
    if (name == "zoneinfo") {
        stdlibModule(I, "datetime");   // klasy datetime / timedelta / ZoneInfo
        return module("zoneinfo", {{"ZoneInfo", classVal(I, g_ziCls)}, {"available_timezones", fn("available_timezones", ziAvailable)}});
    }
    if (name == "os" || name == "os.path") {
#ifdef _WIN32
        const char* sep = "\\"; const char* osn = "nt"; const char* pathsep = ";"; const char* linesep = "\r\n";
#else
        const char* sep = "/"; const char* osn = "posix"; const char* pathsep = ":"; const char* linesep = "\n";
#endif
        Value path = module("os.path", {{"join", fn("join", opJoin)}, {"exists", fn("exists", opExists)}, {"isfile", fn("isfile", opIsfile)},
                                        {"isdir", fn("isdir", opIsdir)}, {"basename", fn("basename", opBasename)},
                                        {"dirname", fn("dirname", opDirname)}, {"splitext", fn("splitext", opSplitext)},
                                        {"abspath", fn("abspath", opAbspath)}, {"getsize", fn("getsize", opGetsize)},
                                        {"getmtime", fn("getmtime", opGetmtime)}, {"sep", mkStr(sep)}});
        if (name == "os.path") return path;
        Value env = mkDict();
#ifdef _WIN32
        _wgetenv(L"PATH");   // inicjalizacja _wenviron
        if (wchar_t** e = _wenviron) {
            for (; *e; e++) {
                int n = WideCharToMultiByte(CP_UTF8, 0, *e, -1, nullptr, 0, nullptr, nullptr);
                std::string s((size_t)std::max(0, n - 1), '\0');
                if (n > 1) WideCharToMultiByte(CP_UTF8, 0, *e, -1, &s[0], n, nullptr, nullptr);
                size_t eq = s.find('=', 1);
                if (eq != std::string::npos) as<DictObj>(env)->set(mkStr(s.substr(0, eq)), mkStr(s.substr(eq + 1)));
            }
        }
#else
        for (char** e = environ; e && *e; e++) {
            std::string s = *e;
            size_t eq = s.find('=');
            if (eq != std::string::npos) as<DictObj>(env)->set(mkStr(s.substr(0, eq)), mkStr(s.substr(eq + 1)));
        }
#endif
        return module("os", {{"getenv", fn("getenv", osGetenv2)}, {"putenv", fn("putenv", osSetenv)}, {"environ", env},
                             {"getcwd", fn("getcwd", osGetcwd)}, {"chdir", fn("chdir", osChdir)}, {"listdir", fn("listdir", osListdir)},
                             {"mkdir", fn("mkdir", osMkdir)}, {"makedirs", fn("makedirs", osMakedirs)}, {"remove", fn("remove", osRemove)},
                             {"unlink", fn("unlink", osRemove)}, {"rmdir", fn("rmdir", osRmdir)}, {"rename", fn("rename", osRename)},
                             {"system", fn("system", osSystem)}, {"cpu_count", fn("cpu_count", osCpuCount)}, {"walk", fn("walk", osWalk)},
                             {"exists", fn("exists", opExists)}, {"path", path}, {"sep", mkStr(sep)}, {"name", mkStr(osn)},
                             {"pathsep", mkStr(pathsep)}, {"linesep", mkStr(linesep)}});
    }
    if (name == "shutil") {
        return module("shutil", {{"copy", fn("copy", shCopy)}, {"copyfile", fn("copyfile", shCopy)}, {"copytree", fn("copytree", shCopytree)},
                                 {"rmtree", fn("rmtree", shRmtree)}, {"move", fn("move", shMove)}, {"which", fn("which", shWhich)}});
    }
    if (name == "glob") return module("glob", {{"glob", fn("glob", globGlob)}, {"fnmatch", fn("fnmatch", fnmatchFn)}});
    if (name == "fnmatch") return module("fnmatch", {{"fnmatch", fn("fnmatch", fnmatchFn)}, {"fnmatchcase", fn("fnmatchcase", fnmatchCaseFn)},
                                                     {"filter", fn("filter", fnmatchFilter)}});
    if (name == "base64") {
        return module("base64", {{"b64encode", fn("b64encode", b64Encode)}, {"b64decode", fn("b64decode", b64Decode)},
                                 {"urlsafe_b64encode", fn("urlsafe_b64encode", b64UrlEncode)}, {"urlsafe_b64decode", fn("urlsafe_b64decode", b64Decode)}});
    }
    if (name == "hashlib") {
        if (!g_hashCls) g_hashCls = nativeClass(I, "hash", nullptr, {{"hexdigest", hHexdigest}, {"digest", hDigest}, {"update", hUpdate}});
        return module("hashlib", {{"md5", fn("md5", hlMd5)}, {"sha1", fn("sha1", hlSha1)}, {"sha256", fn("sha256", hlSha256)}, {"new", fn("new", hlNew)}});
    }
    if (name == "uuid") return module("uuid", {{"uuid4", fn("uuid4", uuid4)}});
    if (name == "statistics") {
        return module("statistics", {{"mean", fn("mean", stMean)}, {"fmean", fn("fmean", stFmean)}, {"median", fn("median", stMedian)},
                                     {"mode", fn("mode", stMode)}, {"variance", fn("variance", stVariance)}, {"pvariance", fn("pvariance", stPvariance)},
                                     {"stdev", fn("stdev", stStdev)}, {"pstdev", fn("pstdev", stPstdev)}, {"quantiles", fn("quantiles", stQuantiles)},
                                     {"covariance", fn("covariance", stCovariance)}, {"correlation", fn("correlation", stCorrelation)},
                                     {"linear_regression", fn("linear_regression", stLinreg)}});
    }
    if (name == "csv") {
        return module("csv", {{"reader", fn("reader", csvReader)}, {"DictReader", fn("DictReader", csvDictReader)},
                              {"format", fn("format", csvFormat)}, {"writerows", fn("writerows", csvWriterows)}});
    }
    if (name == "subprocess") {
        if (!g_procCls) g_procCls = nativeClass(I, "CompletedProcess", nullptr, {{"__repr__", procRepr}});
        return module("subprocess", {{"run", fn("run", spRun)}});
    }
    if (name == "itertools") {
        return module("itertools", {{"product", fn("product", itProduct)}, {"permutations", fn("permutations", itPermutations)},
                                    {"combinations", fn("combinations", itCombinations)},
                                    {"combinations_with_replacement", fn("combinations_with_replacement", itCombRepl)},
                                    {"chain", fn("chain", itChain)}, {"accumulate", fn("accumulate", itAccumulate)},
                                    {"pairwise", fn("pairwise", itPairwise)}, {"zip_longest", fn("zip_longest", itZipLongest)},
                                    {"islice", fn("islice", itIslice)}, {"repeat", fn("repeat", itRepeat)}, {"groupby", fn("groupby", itGroupby)}});
    }
    if (name == "functools") {
        return module("functools", {{"reduce", fn("reduce", ftReduce)}, {"partial", fn("partial", ftPartial)},
                                    {"cache", fn("cache", ftCache)}, {"lru_cache", fn("lru_cache", ftCache)}});
    }
    return Value();
}

bool readAllFileForStdlib(const std::string& path, std::string& out) {
    std::FILE* f = openFileUtf8(path, "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return true;
}

} // namespace ax
