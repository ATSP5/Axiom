// Axiom — zgodność z Pythonem i MATLAB-em: formatowanie "%d" % x, protokół iter/next, del, copy, dir,
// sys.stdout / sys.stderr, eval, oraz funkcje globalne w stylu MATLAB (mean, std, disp, fprintf, tic/toc...).
#include "numeric.h"
#include "parser.h"
#include "tools.h"
#include <algorithm>
#include <chrono>
#include <cstring>

namespace ax {

using namespace nat;
using namespace num;

// ---------------------------------------------------------------- "%s %d" % (a, b)
std::string printfFormat(Interp& I, const std::string& fmt, const std::vector<Value>& args, const Value* mapping, const char* what) {
    std::string out;
    size_t ai = 0;
    for (size_t i = 0; i < fmt.size(); i++) {
        char c = fmt[i];
        if (c != '%') { out += c; continue; }
        if (++i >= fmt.size()) I.raise("ValueError", std::string(what) + ": niepełna specyfikacja formatu");
        if (fmt[i] == '%') { out += '%'; continue; }
        Value keyed;
        bool hasKey = false;
        if (fmt[i] == '(') {
            size_t e = fmt.find(')', i);
            if (e == std::string::npos || !mapping) I.raise("ValueError", std::string(what) + ": format %(nazwa)s wymaga słownika");
            keyed = I.getItem(*mapping, mkStr(fmt.substr(i + 1, e - i - 1)));
            hasKey = true;
            i = e + 1;
        }
        std::string flags;
        while (i < fmt.size() && std::strchr("-+ #0", fmt[i])) flags += fmt[i++];
        auto next = [&]() -> Value {
            if (hasKey) return keyed;
            if (ai >= args.size()) I.raise("TypeError", std::string(what) + ": za mało argumentów dla formatu");
            return args[ai++];
        };
        std::string width, prec;
        if (i < fmt.size() && fmt[i] == '*') { width = std::to_string(next().i); i++; }
        else while (i < fmt.size() && std::isdigit((unsigned char)fmt[i])) width += fmt[i++];
        bool hasPrec = false;
        if (i < fmt.size() && fmt[i] == '.') {
            hasPrec = true;
            i++;
            if (i < fmt.size() && fmt[i] == '*') { prec = std::to_string(next().i); i++; }
            else while (i < fmt.size() && std::isdigit((unsigned char)fmt[i])) prec += fmt[i++];
        }
        while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h')) i++;
        if (i >= fmt.size()) I.raise("ValueError", std::string(what) + ": niepełna specyfikacja formatu");
        char conv = fmt[i];
        Value v = next();
        std::string spec = "%" + flags + width + (hasPrec ? "." + prec : "");
        char buf[512];
        switch (conv) {
            case 'd': case 'i': case 'u': {
                if (isKind(v, Kind::BigInt)) { out += bigToString(v); break; }
                if (!v.isNum()) I.raise("TypeError", std::string(what) + ": %" + conv + " wymaga liczby, nie '" + I.typeName(v) + "'");
                std::snprintf(buf, sizeof buf, (spec + "lld").c_str(), (long long)(v.isFloat() ? (int64_t)v.f : v.isBool() ? (int64_t)v.b : v.i));
                out += buf;
                break;
            }
            case 'x': case 'X': case 'o': case 'c': {
                if (conv == 'c' && isKind(v, Kind::Str)) { out += as<StrObj>(v)->s; break; }
                if (!v.isNum()) I.raise("TypeError", std::string(what) + ": %" + conv + " wymaga liczby całkowitej");
                int64_t n = v.isFloat() ? (int64_t)v.f : v.isBool() ? (int64_t)v.b : v.i;
                if (conv == 'c') { std::string s; utf8Append(s, (uint32_t)n); out += s; break; }
                std::snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(), (long long)n);
                out += buf;
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
                if (!v.isNum()) I.raise("TypeError", std::string(what) + ": %" + conv + " wymaga liczby, nie '" + I.typeName(v) + "'");
                std::snprintf(buf, sizeof buf, (spec + conv).c_str(), v.num());
                out += buf;
                break;
            }
            case 's': case 'r': case 'a': {
                std::string s = conv == 's' ? I.str(v) : I.repr(v);
                if (hasPrec && !prec.empty()) {
                    auto cps = utf8Decode(s);
                    size_t p = (size_t)std::stoul(prec);
                    if (cps.size() > p) s = utf8Encode(cps, 0, p);
                }
                size_t w = width.empty() ? 0 : (size_t)std::stoul(width), len = utf8Length(s);
                if (len < w) { if (flags.find('-') != std::string::npos) s += std::string(w - len, ' '); else s = std::string(w - len, ' ') + s; }
                out += s;
                break;
            }
            default:
                I.raise("ValueError", std::string(what) + ": nieobsługiwany znak formatu '%" + std::string(1, conv) + "'");
        }
    }
    if (!mapping && ai < args.size()) I.raise("TypeError", std::string(what) + ": nie wszystkie argumenty zostały użyte w formacie");
    return out;
}

Value strPercent(Interp& I, const Value& fmt, const Value& arg) {
    const std::string& f = as<StrObj>(fmt)->s;
    if (isKind(arg, Kind::Dict)) return mkStr(printfFormat(I, f, {arg}, &arg, "formatowanie %"));
    if (isKind(arg, Kind::Tuple)) return mkStr(printfFormat(I, f, as<TupleObj>(arg)->items, nullptr, "formatowanie %"));
    return mkStr(printfFormat(I, f, {arg}, nullptr, "formatowanie %"));
}

namespace {

ClassObj *g_iterCls, *g_streamCls;

// ---------------------------------------------------------------- iter / next
Value cIter(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "iter");
    const Value& v = a.pos[0];
    if (isKind(v, Kind::Generator)) return v;
    if (isKind(v, Kind::Instance)) {
        auto* inst = as<InstanceObj>(v);
        if (inst->cls == g_iterCls) return v;
        static int nx = intern("__next__"), it = intern("__iter__");
        if (I.findInstanceMethod(inst, it)) { Args b; Value r = I.callMethod(v, it, b); if (isKind(r, Kind::Generator) || isKind(r, Kind::Instance)) { Args c; c.pos.push_back(r); return cIter(I, Value(), c); } Args c; c.pos.push_back(r); return cIter(I, Value(), c); }
        if (I.findInstanceMethod(inst, nx)) return v;
    }
    Value itv = newInst(I, g_iterCls);
    F(itv, "__elementy__") = mkList(I.toVector(v));
    F(itv, "__pozycja__") = Value::integer(0);
    return itv;
}
Value iterNext(Interp& I, Value self, Args&) {
    auto* items = as<ListObj>(F(self, "__elementy__"));
    Value& pos = F(self, "__pozycja__");
    if (pos.i >= (int64_t)items->items.size()) I.raise("StopIteration", "iterator się wyczerpał");
    return items->items[(size_t)pos.i++];
}
Value iterSelf(Interp&, Value self, Args&) { return self; }
Value cNext(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "next");
    const Value& v = a.pos[0];
    if (isKind(v, Kind::Generator)) {
        Value out;
        if (I.genNext(as<GeneratorObj>(v), Value(), out)) return out;
        if (a.pos.size() > 1) return a.pos[1];
        I.raise("StopIteration", "generator '" + as<GeneratorObj>(v)->name + "' się zakończył");
    }
    static int nx = intern("__next__");
    if (isKind(v, Kind::Instance) && I.findInstanceMethod(as<InstanceObj>(v), nx)) {
        try { Args b; return I.callMethod(v, nx, b); }
        catch (AxThrow& e) {
            if (a.pos.size() > 1 && I.isInstance(e.exc, I.cls("StopIteration"))) return a.pos[1];
            throw;
        }
    }
    I.raise("TypeError", "next(): '" + I.typeName(v) + "' nie jest iteratorem (użyj iter(...))");
}

// ---------------------------------------------------------------- del
Value cDelItem(Interp& I, Value, Args& a) { argCount(I, a, 2, 2, "del"); I.delItem(a.pos[0], a.pos[1]); return Value(); }
Value cDelSlice(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "del");
    Value target = a.pos[0];
    if (Value* b = I.backing(target)) target = *b;
    if (!isKind(target, Kind::List)) I.raise("TypeError", "del x[a:b] działa tylko na listach");
    auto& items = as<ListObj>(target)->items;
    int64_t n = (int64_t)items.size();
    int64_t lo = a.pos[1].isNone() ? 0 : a.pos[1].i, hi = a.pos[2].isNone() ? n : a.pos[2].i;
    if (lo < 0) lo += n;
    if (hi < 0) hi += n;
    lo = std::clamp<int64_t>(lo, 0, n);
    hi = std::clamp<int64_t>(hi, lo, n);
    items.erase(items.begin() + lo, items.begin() + hi);
    return Value();
}
Value cDelattr(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "delattr");
    if (!isKind(a.pos[0], Kind::Instance)) I.raise("TypeError", "delattr(): oczekiwano obiektu");
    auto* inst = as<InstanceObj>(a.pos[0]);
    int id = intern(strOf(I, a.pos[1]));
    for (size_t i = 0; i < inst->fields.size(); i++)
        if (inst->fields[i].first == id) { inst->fields.erase(inst->fields.begin() + (std::ptrdiff_t)i); return Value(); }
    I.raise("AttributeError", "obiekt typu '" + I.typeName(a.pos[0]) + "' nie ma atrybutu '" + nameOf(id) + "'");
}

// ---------------------------------------------------------------- copy / deepcopy / dir / vars
Value copyValue(Interp& I, const Value& v, bool deep, std::unordered_map<Object*, Value>& memo, int depth) {
    if (!v.isObj()) return v;
    if (depth > 2000) I.raise("RecursionError", "deepcopy(): zbyt głębokie zagnieżdżenie");
    auto it = memo.find(v.o.get());
    if (it != memo.end()) return it->second;
    auto rec = [&](const Value& x) { return deep ? copyValue(I, x, true, memo, depth + 1) : x; };
    switch (v.o->kind) {
        case Kind::List: {
            auto n = std::make_shared<ListObj>();
            n->elem = as<ListObj>(v)->elem;
            Value out = Value::obj(n);
            memo[v.o.get()] = out;
            for (auto& x : as<ListObj>(v)->items) n->items.push_back(rec(x));
            return out;
        }
        case Kind::Tuple: {
            if (!deep) return v;
            auto n = std::make_shared<TupleObj>();
            n->names = as<TupleObj>(v)->names;
            for (auto& x : as<TupleObj>(v)->items) n->items.push_back(rec(x));
            return Value::obj(n);
        }
        case Kind::Dict: {
            auto n = std::make_shared<DictObj>();
            n->keyT = as<DictObj>(v)->keyT; n->valT = as<DictObj>(v)->valT;
            Value out = Value::obj(n);
            memo[v.o.get()] = out;
            as<DictObj>(v)->each([&](const Value& k, const Value& x) { n->set(k, rec(x)); });
            return out;
        }
        case Kind::Set: {
            auto n = std::make_shared<SetObj>();
            n->elem = as<SetObj>(v)->elem;
            as<SetObj>(v)->d.each([&](const Value& k, const Value&) { n->d.set(k, Value()); });
            return Value::obj(n);
        }
        case Kind::Matrix: {
            Value o = mkMatrix(mp(v)->r, mp(v)->c, 0);
            mp(o)->d = mp(v)->d;
            mp(o)->im = mp(v)->im;
            mp(o)->isBool = mp(v)->isBool;
            return o;
        }
        case Kind::Instance: {
            auto* src = as<InstanceObj>(v);
            auto n = std::make_shared<InstanceObj>(src->cls, src->clsRef);
            Value out = Value::obj(n);
            memo[v.o.get()] = out;
            for (auto& f : src->fields) n->fields.emplace_back(f.first, rec(f.second));
            return out;
        }
        default: return v;
    }
}
Value cCopy(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "copy"); std::unordered_map<Object*, Value> m; return copyValue(I, a.pos[0], false, m, 0); }
Value cDeepcopy(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "deepcopy"); std::unordered_map<Object*, Value> m; return copyValue(I, a.pos[0], true, m, 0); }

std::vector<std::string> memberNames(Interp& I, const Value& v) {
    std::vector<std::string> names;
    if (isKind(v, Kind::Instance)) {
        auto* inst = as<InstanceObj>(v);
        for (auto& f : inst->fields) names.push_back(nameOf(f.first));
        for (ClassObj* c : inst->cls->mro) for (auto& at : c->attrs) names.push_back(nameOf(at.first));
    } else if (isKind(v, Kind::Class)) {
        for (ClassObj* c : as<ClassObj>(v)->mro) for (auto& at : c->attrs) names.push_back(nameOf(at.first));
    } else if (isKind(v, Kind::Module)) {
        auto* m = as<ModuleObj>(v);
        for (auto& n : m->natives) names.push_back(nameOf(n.first));
        if (m->env) for (auto& var : m->env->vars) names.push_back(nameOf(var.name));
    }
    (void)I;
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}
Value cDir(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "dir");
    std::vector<Value> out;
    for (auto& n : memberNames(I, a.pos[0])) if (n.rfind("__", 0) != 0) out.push_back(mkStr(n));
    return mkList(out);
}
Value cVars(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "vars");
    Value d = mkDict();
    if (isKind(a.pos[0], Kind::Instance)) {
        for (auto& f : as<InstanceObj>(a.pos[0])->fields) if (nameOf(f.first).rfind("__", 0) != 0) as<DictObj>(d)->set(mkStr(nameOf(f.first)), f.second);
    } else if (isKind(a.pos[0], Kind::Module) && as<ModuleObj>(a.pos[0])->env) {
        for (auto& var : as<ModuleObj>(a.pos[0])->env->vars) as<DictObj>(d)->set(mkStr(nameOf(var.name)), var.v);
    } else I.raise("TypeError", "vars(): oczekiwano obiektu albo modułu");
    return d;
}
// eval("wyrażenie", zmienne = {}) — wyrażenie obliczane w nowym zasięgu z podanymi zmiennymi
Value cEval(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "eval");
    std::string src = strOf(I, a.pos[0]);
    EnvRef env = newEnv(I.builtins, true);
    static const std::string* fname = new std::string("<eval>");
    env->file = fname;
    if (a.pos.size() > 1) {
        if (!isKind(a.pos[1], Kind::Dict)) I.raise("TypeError", "eval(): zmienne muszą być słownikiem");
        as<DictObj>(a.pos[1])->each([&](const Value& k, const Value& v) { env->define(intern(strOf(I, k)), v); });
    }
    Node* prog;
    try { prog = parseSource("__wynik__ = (" + src + ");", "<eval>"); }
    catch (SyntaxError& se) { I.raise("SyntaxError", std::string("eval(): ") + se.what()); }
    I.execStatements(prog, env);
    Var* r = env->find(intern("__wynik__"));
    return r ? r->v : Value();
}
// exec("instrukcje", zmienne = {}) — zwraca słownik zmiennych po wykonaniu
Value cExec(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "exec");
    EnvRef env = newEnv(I.builtins, true);
    static const std::string* fname = new std::string("<exec>");
    env->file = fname;
    Value d = a.pos.size() > 1 ? a.pos[1] : mkDict();
    if (!isKind(d, Kind::Dict)) I.raise("TypeError", "exec(): zmienne muszą być słownikiem");
    as<DictObj>(d)->each([&](const Value& k, const Value& v) { env->define(intern(strOf(I, k)), v); });
    try { I.runModuleSource(strOf(I, a.pos[0]), "<exec>", env); }
    catch (SyntaxError& se) { I.raise("SyntaxError", std::string("exec(): ") + se.what()); }
    for (auto& var : env->vars) as<DictObj>(d)->set(mkStr(nameOf(var.name)), var.v);
    return d;
}

// ---------------------------------------------------------------- sys.stdout / sys.stderr
Value streamWrite(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "write");
    std::string s = I.str(a.pos[0]);
    bool err = F(self, "__err__").b;
    if (g_outputHook) g_outputHook(s, err);
    else std::fwrite(s.data(), 1, s.size(), err ? stderr : stdout);
    return Value::integer((int64_t)utf8Length(s));
}
Value streamFlush(Interp&, Value self, Args&) { std::fflush(F(self, "__err__").b ? stderr : stdout); return Value(); }
Value streamReadline(Interp&, Value, Args&) {
    std::string line;
    int c;
    while ((c = std::fgetc(stdin)) != EOF) { line += (char)c; if (c == '\n') break; }
    return mkStr(line);
}
Value streamRead(Interp&, Value, Args&) {
    std::string all;
    int c;
    while ((c = std::fgetc(stdin)) != EOF) all += (char)c;
    return mkStr(all);
}

// ---------------------------------------------------------------- funkcje w stylu MATLAB
Value viaMethod(Interp& I, Args& a, const char* name) {
    if (a.pos.empty()) I.raise("TypeError", std::string(name) + "(): brak argumentu");
    Value m = toMat(I, a.pos[0]);
    Args rest;
    rest.pos.assign(a.pos.begin() + 1, a.pos.end());
    rest.kw = a.kw;
    return I.callMethod(m, intern(name), rest);
}
#define VIA(fname, mname) Value fname(Interp& I, Value, Args& a) { return viaMethod(I, a, mname); }
VIA(mMean, "mean") VIA(mMedian, "median") VIA(mStd, "std") VIA(mVar, "var") VIA(mCumsum, "cumsum") VIA(mProd, "prod")
VIA(mSort, "sort") VIA(mArgmax, "argmax") VIA(mArgmin, "argmin")
#undef VIA
Value elementwise(Interp& I, Args& a, const char* fn, double (*f)(double), bool boolOut) {
    argCount(I, a, 1, 1, fn);
    const Value& v = a.pos[0];
    if (v.isNum()) { double r = f(v.num()); return boolOut ? Value::boolean(r != 0) : Value::flt(r); }
    Value m = toMat(I, v);
    for (double& d : mp(m)->d) d = f(d);
    mp(m)->isBool = boolOut;
    return m;
}
Value mIsnan(Interp& I, Value, Args& a) { return elementwise(I, a, "isnan", [](double x) { return std::isnan(x) ? 1.0 : 0.0; }, true); }
Value mIsinf(Interp& I, Value, Args& a) { return elementwise(I, a, "isinf", [](double x) { return std::isinf(x) ? 1.0 : 0.0; }, true); }
Value mFix(Interp& I, Value, Args& a) { return elementwise(I, a, "fix", [](double x) { return std::trunc(x); }, false); }
Value mSign(Interp& I, Value, Args& a) { return elementwise(I, a, "sign", [](double x) { return x > 0 ? 1.0 : x < 0 ? -1.0 : 0.0; }, false); }
Value binaryNum(Interp& I, Args& a, const char* fn, double (*f)(double, double)) {
    argCount(I, a, 2, 2, fn);
    if (a.pos[0].isNum() && a.pos[1].isNum()) {
        double r = f(a.pos[0].num(), a.pos[1].num());
        if (a.pos[0].isInt() && a.pos[1].isInt() && r == std::floor(r) && std::fabs(r) < 9e15) return Value::integer((int64_t)r);
        return Value::flt(r);
    }
    Value x = toMat(I, a.pos[0]), y = toMat(I, a.pos[1]);
    M *mx = mp(x), *my = mp(y);
    if (my->d.size() == 1) { for (double& d : mx->d) d = f(d, my->d[0]); return x; }
    if (mx->d.size() == 1) { double s = mx->d[0]; for (double& d : my->d) d = f(s, d); return y; }
    if (mx->r != my->r || mx->c != my->c) I.raise("ValueError", std::string(fn) + "(): niezgodne wymiary");
    for (size_t i = 0; i < mx->d.size(); i++) mx->d[i] = f(mx->d[i], my->d[i]);
    return x;
}
Value mMod(Interp& I, Value, Args& a) { return binaryNum(I, a, "mod", [](double x, double y) { return y == 0 ? x : x - std::floor(x / y) * y; }); }
Value mRem(Interp& I, Value, Args& a) { return binaryNum(I, a, "rem", [](double x, double y) { return y == 0 ? NAN : std::fmod(x, y); }); }
Value mLength(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "length");
    if (isM(a.pos[0])) return Value::integer(mp(a.pos[0])->d.empty() ? 0 : std::max(mp(a.pos[0])->r, mp(a.pos[0])->c));
    return Value::integer(I.length(a.pos[0]));
}
Value mNdims(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "ndims"); return Value::integer(2); }
Value mIsempty(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "isempty");
    if (a.pos[0].isNone()) return Value::boolean(true);
    if (isM(a.pos[0])) return Value::boolean(mp(a.pos[0])->d.empty());
    if (a.pos[0].isNum()) return Value::boolean(false);
    return Value::boolean(I.length(a.pos[0]) == 0);
}
void emit(const std::string& s) {
    if (g_outputHook) g_outputHook(s, false);
    else std::fwrite(s.data(), 1, s.size(), stdout);
}
Value mDisp(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "disp"); emit(I.str(a.pos[0]) + "\n"); return Value(); }
std::string unescapeFmt(const std::string& s) { return s; }
Value mSprintf(Interp& I, Value, Args& a) {
    if (a.pos.empty()) I.raise("TypeError", "sprintf(): brak formatu");
    std::vector<Value> args;
    for (size_t i = 1; i < a.pos.size(); i++) {
        if (matrixIsComplex(a.pos[i])) I.raise("TypeError", "sprintf(): macierze zespolone — formatuj real(A) i imag(A) osobno");
        if (isM(a.pos[i])) for (double d : mp(a.pos[i])->d) args.push_back(d == std::floor(d) && std::fabs(d) < 9e15 ? Value::integer((int64_t)d) : Value::flt(d));
        else args.push_back(a.pos[i]);
    }
    return mkStr(printfFormat(I, unescapeFmt(strOf(I, a.pos[0])), args, nullptr, "sprintf()"));
}
Value mFprintf(Interp& I, Value, Args& a) { Value s = mSprintf(I, Value(), a); emit(as<StrObj>(s)->s); return Value(); }
std::vector<double> g_tics;
double nowS() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
Value mTic(Interp&, Value, Args&) { g_tics.push_back(nowS()); return Value(); }
Value mToc(Interp& I, Value, Args&) {
    if (g_tics.empty()) I.raise("RuntimeError", "toc(): najpierw wywołaj tic()");
    return Value::flt(nowS() - g_tics.back());
}
Value mNum2str(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "num2str");
    if (a.pos.size() == 2 && isKind(a.pos[1], Kind::Str)) return mkStr(printfFormat(I, as<StrObj>(a.pos[1])->s, {a.pos[0]}, nullptr, "num2str()"));
    if (a.pos.size() == 2) { char buf[64]; std::snprintf(buf, sizeof buf, "%.*g", (int)argInt(I, a, 1, "num2str"), argNum(I, a, 0, "num2str")); return mkStr(buf); }
    return mkStr(I.str(a.pos[0]));
}
Value mStr2num(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "str2num");
    std::string s = strOf(I, a.pos[0]);
    char* end;
    double d = std::strtod(s.c_str(), &end);
    while (*end == ' ') end++;
    if (end == s.c_str() || *end) I.raise("ValueError", "str2num(): '" + s + "' nie jest liczbą");
    if (s.find_first_of(".eE") == std::string::npos && std::fabs(d) < 9e15) return Value::integer((int64_t)d);
    return Value::flt(d);
}
Value mStrcat(Interp& I, Value, Args& a) { std::string s; for (auto& v : a.pos) s += I.str(v); return mkStr(s); }
Value mStrsplit(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "strsplit");
    Args b;
    if (a.pos.size() > 1) b.pos.push_back(a.pos[1]);
    return I.callMethod(a.pos[0], intern("split"), b);
}
Value mUpper(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "upper"); return mkStr(strUpper(strOf(I, a.pos[0]))); }
Value mLower(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "lower"); return mkStr(strLower(strOf(I, a.pos[0]))); }
Value mError(Interp& I, Value, Args& a) {
    if (a.pos.empty()) I.raise("RuntimeError", "error()");
    std::vector<Value> rest(a.pos.begin() + 1, a.pos.end());
    I.raise("RuntimeError", rest.empty() ? I.str(a.pos[0]) : printfFormat(I, strOf(I, a.pos[0]), rest, nullptr, "error()"));
}
Value mEprint(Interp& I, Value, Args& a) {
    std::string line;
    for (size_t i = 0; i < a.pos.size(); i++) { if (i) line += " "; line += I.str(a.pos[i]); }
    line += "\n";
    std::fflush(stdout);
    if (g_outputHook) g_outputHook(line, true); else std::fwrite(line.data(), 1, line.size(), stderr);
    return Value();
}
Value mClamp(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "clamp");
    if (I.compare(a.pos[0], a.pos[1]) < 0) return a.pos[1];
    if (I.compare(a.pos[0], a.pos[2]) > 0) return a.pos[2];
    return a.pos[0];
}

} // namespace

Value sysStream(Interp& I, bool err) {
    Value s = newInst(I, g_streamCls);
    F(s, "__err__") = Value::boolean(err);
    return s;
}
// print(..., file = obiekt): zapis przez obiekt.write(tekst); false = to nie jest obiekt z write
bool writeToFileObject(Interp& I, const Value& file, const std::string& text) {
    if (isKind(file, Kind::File)) {
        Args a;
        a.pos.push_back(mkStr(text));
        I.callMethod(file, intern("write"), a);
        return true;
    }
    static int w = intern("write");
    if (isKind(file, Kind::Instance) && I.findInstanceMethod(as<InstanceObj>(file), w)) {
        Args a;
        a.pos.push_back(mkStr(text));
        I.callMethod(file, w, a);
        return true;
    }
    return false;
}

Value copyModule(Interp& I) {
    return module("copy", {{"copy", I.builtins->find(intern("copy"))->v}, {"deepcopy", I.builtins->find(intern("deepcopy"))->v}});
}

// A[end] / A[end - 1, :] — ostatni indeks w danym wymiarze (indeksy od 0, więc end == rozmiar - 1)
Value cEnd(Interp& I, Value, Args& a) {
    argCount(I, a, 3, 3, "__end__");
    const Value& obj = a.pos[0];
    int64_t dim = a.pos[1].i, n = a.pos[2].i;
    if (n > 1 && isKind(obj, Kind::Matrix)) {
        auto* m = as<MatrixObj>(obj);
        if (dim > 1) I.raise("IndexError", "end: macierz ma 2 wymiary");
        return Value::integer((int64_t)(dim == 0 ? m->r : m->c) - 1);
    }
    if (n > 1 && dim > 0) I.raise("IndexError", "end: wielowymiarowe indeksowanie obsługują tylko macierze");
    return Value::integer(I.length(obj) - 1);
}

// p with { x = 5 } — płytka kopia obiektu (class / struct / record) albo słownika z podmienionymi polami.
// Pola readonly można tu ustawić (jak `with` dla rekordów w C#); nieznane pole to błąd.
Value cWith(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "with");
    const Value& src = a.pos[0];
    if (isKind(src, Kind::Dict)) {
        Value out = mkDict();
        auto* d = as<DictObj>(out);
        as<DictObj>(src)->each([&](const Value& k, const Value& v) { d->set(k, v); });
        for (auto& kv : a.kw) d->set(mkStr(nameOf(kv.first)), kv.second);
        return out;
    }
    if (!isKind(src, Kind::Instance)) I.raise("TypeError", "'with { ... }' wymaga obiektu klasy, struktury, rekordu albo słownika, nie '" + I.typeName(src) + "'");
    auto* in = as<InstanceObj>(src);
    auto cp = std::make_shared<InstanceObj>(in->cls, in->clsRef);
    cp->fields = in->fields;
    for (auto& kv : a.kw) {
        Value* f = cp->field(kv.first);
        if (!f) I.raise("AttributeError", "'with': typ '" + I.typeName(src) + "' nie ma pola '" + nameOf(kv.first) + "'");
        *f = kv.second;
    }
    return Value::obj(cp);
}

void installCompat(Interp& I, const EnvRef& builtins) {
    auto def = [&](const char* n, NativeFn f) { builtins->define(intern(n), mkBuiltin(n, f)); };
    def("__end__", cEnd); def("__with__", cWith);
    g_iterCls = nativeClass(I, "iterator", nullptr, {{"__next__", iterNext}, {"__iter__", iterSelf}});
    g_streamCls = nativeClass(I, "TextStream", nullptr, {{"write", streamWrite}, {"flush", streamFlush}, {"readline", streamReadline},
                                                         {"read", streamRead}});
    def("iter", cIter); def("next", cNext); def("__delitem__", cDelItem); def("__delslice__", cDelSlice); def("delattr", cDelattr);
    def("copy", cCopy); def("deepcopy", cDeepcopy); def("dir", cDir); def("vars", cVars); def("eval", cEval); def("exec", cExec);
    def("mean", mMean); def("median", mMedian); def("std", mStd); def("var", mVar); def("cumsum", mCumsum); def("prod", mProd);
    def("sort", mSort); def("argmax", mArgmax); def("argmin", mArgmin); def("isnan", mIsnan); def("isinf", mIsinf); def("fix", mFix);
    def("sign", mSign); def("mod", mMod); def("rem", mRem); def("length", mLength); def("ndims", mNdims); def("isempty", mIsempty);
    def("disp", mDisp); def("sprintf", mSprintf); def("fprintf", mFprintf); def("printf", mFprintf); def("tic", mTic); def("toc", mToc);
    def("num2str", mNum2str); def("str2num", mStr2num); def("strcat", mStrcat); def("strsplit", mStrsplit); def("upper", mUpper);
    def("lower", mLower); def("error", mError); def("eprint", mEprint); def("clamp", mClamp);
    if (!builtins->find(intern("pi"))) builtins->define(intern("pi"), Value::flt(3.14159265358979323846));
}

} // namespace ax
