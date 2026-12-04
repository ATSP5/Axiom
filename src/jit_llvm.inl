// Axiom — backend LLVM (etap 2: Native Compiler) dla typowanego podzbioru @jit / @aot / @parallel.
// Plik dołączany do jit.cpp (wewnątrz jego przestrzeni nazw): korzysta z wyniku tego samego wnioskowania
// typów (Fn, LVar, TU), więc oba backendy mają jedną semantykę. Generator tworzy tekstowy LLVM IR
// (wskaźniki nieprzezroczyste, LLVM >= 15), a ten jest wykonywany:
//   1) w procesie, przez LLVM ORC LLJIT z biblioteki LLVM-C ładowanej dynamicznie (LLVM-C.dll / libLLVM.so),
//   2) albo kompilowany przez `clang` do biblioteki w .axcache (jak backend C++).
// Konstrukcje, których backend LLVM nie obsługuje, zgłaszają NotCompilable — wtedy działa backend C++.
// Kod nie odwołuje się do żadnych symboli zewnętrznych: funkcje matematyczne, błędy, macierze i pula
// wątków są dostępne przez wskaźniki w AxCtx (patrz jit.cpp), więc moduł nie wymaga linkowania z libm/CRT.

// ======================================================================= generator LLVM IR
const char* llty(JT t) {
    switch (t) {
        case JT::Bool: return "i1";
        case JT::I64: return "i64";
        case JT::F64: return "double";
        case JT::Mat: return "%AxMat";
        case JT::ArrF: case JT::ArrI: return "%AxArr";
        default: return "void";
    }
}
std::string llZero(JT t) {
    switch (t) {
        case JT::Bool: return "false";
        case JT::I64: return "0";
        case JT::F64: return "0.0";
        default: return "zeroinitializer";
    }
}
std::string llDouble(double v) {
    uint64_t bits;
    std::memcpy(&bits, &v, 8);
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llX", (unsigned long long)bits);
    return b;
}
// komunikat przekazywany do snprintf po stronie hosta: '%' musi być podwojony
std::string pctEscape(const std::string& s) {
    std::string o;
    for (char c : s) { o += c; if (c == '%') o += '%'; }
    return o;
}

// indeksy funkcji w tablicach ctx->math1 / ctx->math2 (zgodne z g_math1 / g_math2 w jit.cpp)
int math1Index(const std::string& n) {
    static const char* names[] = {"sin", "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh", "exp", "log", "log10", "log2", "floor", "ceil", "trunc"};
    for (int i = 0; i < 16; i++) if (n == names[i]) return i;
    return -1;
}
enum { M2_FMOD = 0, M2_POW = 1, M2_ATAN2 = 2, M2_HYPOT = 3 };

struct LV { std::string v; JT t = JT::None; bool intLit = false; int64_t lit = 0; };

struct LLFn {
    std::string allocas, code, cur = "entry", unwind = "unwind";
    int tmp = 0;
    bool term = false, isBody = false;
    std::map<LVar*, std::string> slot;     // zmienna -> wskaźnik (alloca albo wskaźnik z env)
    std::vector<LVar*> order;              // kolejność slotów (do env pętli równoległej)
    std::string ctx = "%ctx", G = "%G";
    JT ret = JT::Void;
    std::vector<std::pair<std::string, std::string>> loops;   // (continue, break)
};

struct LLGen {
    TU& tu;
    bool win;
    std::string consts, helpers, funcs, suffix = "AXSFX";
    std::map<std::string, std::string> strs;
    Fn* fn = nullptr;
    LLFn* F = nullptr;
    std::vector<std::unordered_map<int, LVar*>> scopes;
    int parDepth = -1, loopDepth = 0, parLoopDepth = -1, bodies = 0;
    std::set<LVar*> reductions;

    LLGen(TU& t) : tu(t) {
#ifdef _WIN32
        win = true;
#else
        win = false;
#endif
    }

    // ---- podstawowe elementy
    std::string S(const std::string& s) {
        auto it = strs.find(s);
        if (it != strs.end()) return it->second;
        std::string name = "@.s" + std::to_string(strs.size());
        std::string enc;
        static const char* hx = "0123456789ABCDEF";
        for (unsigned char c : s) {
            if (c >= 32 && c < 127 && c != '"' && c != '\\') enc += (char)c;
            else { enc += '\\'; enc += hx[c >> 4]; enc += hx[c & 15]; }
        }
        consts += name + " = private unnamed_addr constant [" + std::to_string(s.size() + 1) + " x i8] c\"" + enc + "\\00\"\n";
        strs[s] = name;
        return name;
    }
    std::string T() { return "%t" + std::to_string(F->tmp++); }
    std::string Lbl(const char* p) { return std::string(p) + std::to_string(F->tmp++); }
    void ins(const std::string& s) {
        if (F->term) label(Lbl("dead"));
        F->code += "  " + s + "\n";
    }
    std::string val(const std::string& rhs) { std::string t = T(); ins(t + " = " + rhs); return t; }
    void label(const std::string& l) { F->code += l + ":\n"; F->term = false; F->cur = l; }
    void place(const std::string& l) { if (!F->term) { F->code += "  br label %" + l + "\n"; } label(l); }
    void br(const std::string& l) { ins("br label %" + l); F->term = true; }
    void condbr(const std::string& c, const std::string& a, const std::string& b) { ins("br i1 " + c + ", label %" + a + ", label %" + b); F->term = true; }
    std::string alloca(const std::string& ty) {
        std::string p = "%a" + std::to_string(F->tmp++);
        F->allocas += "  " + p + " = alloca " + ty + ", align 16\n";
        return p;
    }

    std::string ctxField(int idx) {
        std::string p = val("getelementptr %AxCtx, ptr " + F->ctx + ", i32 0, i32 " + std::to_string(idx));
        return val("load ptr, ptr " + p);
    }
    void raiseNow(int kind, const std::string& fmt, const std::string& a = "0") {
        std::string f = ctxField(4);
        ins("call void " + f + "(ptr " + F->ctx + ", i32 " + std::to_string(kind) + ", ptr " + S(fmt) + ", i64 " + a + ")");
        br(F->unwind);
    }
    void guard(const std::string& bad, int kind, const std::string& fmt, const std::string& a = "0") {
        std::string e = Lbl("err"), ok = Lbl("ok");
        condbr(bad, e, ok);
        label(e);
        raiseNow(kind, fmt, a);
        label(ok);
    }
    void checkErr() {
        std::string e = val(F->isBody ? "load atomic i32, ptr " + F->ctx + " monotonic, align 4" : "load i32, ptr " + F->ctx + ", align 4");
        std::string c = val("icmp ne i32 " + e + ", 0");
        std::string ok = Lbl("ok");
        condbr(c, F->unwind, ok);
        label(ok);
    }
    std::string math1(int idx, const std::string& x) {
        std::string tab = ctxField(7);
        std::string pp = val("getelementptr ptr, ptr " + tab + ", i64 " + std::to_string(idx));
        std::string fp = val("load ptr, ptr " + pp);
        return val("call double " + fp + "(double " + x + ")");
    }
    std::string math2(int idx, const std::string& a, const std::string& b) {
        std::string tab = ctxField(8);
        std::string pp = val("getelementptr ptr, ptr " + tab + ", i64 " + std::to_string(idx));
        std::string fp = val("load ptr, ptr " + pp);
        return val("call double " + fp + "(double " + a + ", double " + b + ")");
    }

    // ---- zmienne (te same reguły zasięgu co w Gen)
    LVar* lookup(int name) {
        for (size_t i = scopes.size(); i-- > 0;) { auto it = scopes[i].find(name); if (it != scopes[i].end()) return it->second; }
        return nullptr;
    }
    std::string slotOf(LVar* v) {
        auto it = F->slot.find(v);
        if (it != F->slot.end()) return it->second;
        if (v->t == JT::None || v->t == JT::Void) throw NotCompilable{"LLVM: zmienna bez typu", 0};
        std::string p = alloca(llty(v->t));
        F->slot[v] = p;
        F->order.push_back(v);
        return p;
    }
    LVar* declare(Node* site, int name) {
        auto& sl = fn->vars[{site, name}];
        if (!sl) throw NotCompilable{"LLVM: zmienna '" + nameOf(name) + "' poza analizą typów", site ? site->line : 0};
        scopes.back()[name] = sl.get();
        slotOf(sl.get());
        return sl.get();
    }
    void storeVar(LVar* v, const LV& x) { ins("store " + std::string(llty(v->t)) + " " + x.v + ", ptr " + slotOf(v)); }
    LV loadVar(LVar* v) { return LV{val("load " + std::string(llty(v->t)) + ", ptr " + slotOf(v)), v->t}; }

    // ---- konwersje
    LV conv(LV e, JT to, Node* at) {
        if (e.t == to) return e;
        if (to == JT::F64 && e.t == JT::I64) return LV{val("sitofp i64 " + e.v + " to double"), JT::F64};
        if (to == JT::F64 && e.t == JT::Bool) return LV{val("uitofp i1 " + e.v + " to double"), JT::F64};
        if (to == JT::I64 && e.t == JT::Bool) return LV{val("zext i1 " + e.v + " to i64"), JT::I64};
        nope(at, std::string("LLVM: konwersja ") + ctype(e.t) + " -> " + ctype(to));
    }
    std::string truthy(const LV& e, Node* at) {
        if (e.t == JT::Bool) return e.v;
        if (e.t == JT::I64) return val("icmp ne i64 " + e.v + ", 0");
        if (e.t == JT::F64) return val("fcmp une double " + e.v + ", 0.0");
        nope(at, "wartość logiczna macierzy / listy");
    }
    LV withRange(LV x, JT t, const Rng& rg) {
        if (rg.on && t == JT::I64) {
            std::string lo = val("icmp slt i64 " + x.v + ", " + std::to_string(rg.lo));
            std::string hi = val("icmp sgt i64 " + x.v + ", " + std::to_string(rg.hi));
            guard(val("or i1 " + lo + ", " + hi), 4, "wartość %lld poza zakresem typu " + rg.name, x.v);
            return x;
        }
        if (rg.f32 && t == JT::F64) {
            std::string f = val("fptrunc double " + x.v + " to float");
            return LV{val("fpext float " + f + " to double"), JT::F64};
        }
        return x;
    }
    std::string D(const LV& x, Node* at) { return conv(x, JT::F64, at).v; }
    std::string I(const LV& x, Node* at) { return x.t == JT::Bool ? conv(x, JT::I64, at).v : x.v; }

    // ---- nazwy spoza funkcji (zmienne modułu w tablicy G)
    bool findOuter(int name, EnvRef& where, Value& v) {
        for (EnvRef e = fn->closure; e; e = e->parent)
            if (auto* var = e->find(name)) { where = e; v = var->v; return true; }
        return false;
    }
    LV nameRef(Node* e) {
        if (LVar* v = lookup(e->name)) return loadVar(v);
        EnvRef where;
        Value v;
        if (!findOuter(e->name, where, v)) nope(e, "nazwa '" + nameOf(e->name) + "' nie jest zdefiniowana");
        JT t;
        if (v.isBool()) t = JT::Bool;
        else if (v.isInt()) t = JT::I64;
        else if (v.isFloat()) t = JT::F64;
        else if (isKind(v, Kind::Matrix)) t = JT::Mat;
        else nope(e, "zmienna zewnętrzna '" + nameOf(e->name) + "' typu " + tu.I.typeName(v));
        int idx = tu.globalIndex(where, e->name, t);
        std::string p = val("getelementptr i8, ptr " + F->G + ", i64 " + std::to_string(32 * idx));
        if (t == JT::Bool) { std::string x = val("load i64, ptr " + p); return LV{val("icmp ne i64 " + x + ", 0"), JT::Bool}; }
        return LV{val("load " + std::string(llty(t)) + ", ptr " + p), t};
    }

    // ---- operatory (semantyka jak w prelude C++)
    LV arith(int op, LV a, LV b, Node* at) {
        if (!isNum(a.t) || !isNum(b.t)) nope(at, std::string("operator '") + opName(op) + "' na macierzach / listach (w @jit tylko na liczbach)");
        bool fl = a.t == JT::F64 || b.t == JT::F64;
        switch (op) {
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_EMUL: {
                const char* io = op == OP_ADD ? "add" : op == OP_SUB ? "sub" : "mul";
                const char* fo = op == OP_ADD ? "fadd" : op == OP_SUB ? "fsub" : "fmul";
                if (fl) return LV{val(std::string(fo) + " double " + D(a, at) + ", " + D(b, at)), JT::F64};
                return LV{val(std::string(io) + " i64 " + I(a, at) + ", " + I(b, at)), JT::I64};
            }
            case OP_DIV: case OP_EDIV: {
                std::string x = D(a, at), y = D(b, at);
                guard(val("fcmp oeq double " + y + ", 0.0"), 1, "dzielenie przez zero");
                return LV{val("fdiv double " + x + ", " + y), JT::F64};
            }
            case OP_FLOORDIV: {
                if (fl) {
                    std::string x = D(a, at), y = D(b, at);
                    guard(val("fcmp oeq double " + y + ", 0.0"), 1, "dzielenie całkowite przez zero");
                    return LV{math1(13, val("fdiv double " + x + ", " + y)), JT::F64};
                }
                std::string x = I(a, at), y = I(b, at);
                guard(val("icmp eq i64 " + y + ", 0"), 1, "dzielenie całkowite przez zero");
                std::string q = val("sdiv i64 " + x + ", " + y), r = val("srem i64 " + x + ", " + y);
                std::string nz = val("icmp ne i64 " + r + ", 0");
                std::string sx = val("icmp slt i64 " + x + ", 0"), sy = val("icmp slt i64 " + y + ", 0");
                std::string adj = val("and i1 " + nz + ", " + val("xor i1 " + sx + ", " + sy));
                return LV{val("sub i64 " + q + ", " + val("zext i1 " + adj + " to i64")), JT::I64};
            }
            case OP_MOD: {
                if (fl) {
                    std::string x = D(a, at), y = D(b, at);
                    guard(val("fcmp oeq double " + y + ", 0.0"), 1, "modulo przez zero");
                    std::string m = math2(M2_FMOD, x, y);
                    std::string nz = val("fcmp une double " + m + ", 0.0");
                    std::string sm = val("fcmp olt double " + m + ", 0.0"), sy = val("fcmp olt double " + y + ", 0.0");
                    std::string adj = val("and i1 " + nz + ", " + val("xor i1 " + sm + ", " + sy));
                    std::string mb = val("fadd double " + m + ", " + y);
                    return LV{val("select i1 " + adj + ", double " + mb + ", double " + m), JT::F64};
                }
                std::string x = I(a, at), y = I(b, at);
                guard(val("icmp eq i64 " + y + ", 0"), 1, "modulo przez zero");
                std::string m = val("srem i64 " + x + ", " + y);
                std::string nz = val("icmp ne i64 " + m + ", 0");
                std::string sm = val("icmp slt i64 " + m + ", 0"), sy = val("icmp slt i64 " + y + ", 0");
                std::string adj = val("and i1 " + nz + ", " + val("xor i1 " + sm + ", " + sy));
                std::string mb = val("add i64 " + m + ", " + y);
                return LV{val("select i1 " + adj + ", i64 " + mb + ", i64 " + m), JT::I64};
            }
            case OP_POW: case OP_EPOW: {
                if (!fl) {
                    if (b.intLit && b.lit < 0) return LV{math2(M2_POW, D(a, at), D(b, at)), JT::F64};
                    std::string x = I(a, at);
                    if (b.intLit && b.lit == 2) return LV{val("mul i64 " + x + ", " + x), JT::I64};
                    std::string r = val("call i64 @ax_ipow(ptr " + F->ctx + ", i64 " + x + ", i64 " + I(b, at) + ")");
                    checkErr();
                    return LV{r, JT::I64};
                }
                std::string x = D(a, at);
                if (b.intLit && b.lit == 2) return LV{val("fmul double " + x + ", " + x), JT::F64};
                return LV{math2(M2_POW, x, D(b, at)), JT::F64};
            }
            case OP_BAND: case OP_BOR: case OP_BXOR: {
                if (fl) nope(at, "operator bitowy na liczbach zmiennoprzecinkowych");
                const char* o = op == OP_BAND ? "and" : op == OP_BOR ? "or" : "xor";
                return LV{val(std::string(o) + " i64 " + I(a, at) + ", " + I(b, at)), JT::I64};
            }
            case OP_SHL: case OP_SHR: {
                if (fl) nope(at, "przesunięcie bitowe liczb zmiennoprzecinkowych");
                std::string r = val(std::string("call i64 ") + (op == OP_SHL ? "@ax_shl" : "@ax_shr") + "(ptr " + F->ctx + ", i64 " + I(a, at) + ", i64 " + I(b, at) + ")");
                checkErr();
                return LV{r, JT::I64};
            }
            case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
                if (fl) {
                    const char* c = op == OP_EQ ? "oeq" : op == OP_NE ? "une" : op == OP_LT ? "olt" : op == OP_LE ? "ole" : op == OP_GT ? "ogt" : "oge";
                    return LV{val(std::string("fcmp ") + c + " double " + D(a, at) + ", " + D(b, at)), JT::Bool};
                }
                const char* c = op == OP_EQ ? "eq" : op == OP_NE ? "ne" : op == OP_LT ? "slt" : op == OP_LE ? "sle" : op == OP_GT ? "sgt" : "sge";
                return LV{val(std::string("icmp ") + c + " i64 " + I(a, at) + ", " + I(b, at)), JT::Bool};
            }
            default: nope(at, std::string("operator '") + opName(op) + "'");
        }
    }

    // ---- wywołania
    Value resolveCallee(Node* cal) {
        if (cal->k == NK::Name) {
            if (lookup(cal->name)) nope(cal, "wywołanie zmiennej lokalnej '" + nameOf(cal->name) + "'");
            EnvRef where;
            Value v;
            if (!findOuter(cal->name, where, v)) nope(cal, "nazwa '" + nameOf(cal->name) + "' nie jest zdefiniowana");
            return v;
        }
        if (cal->k == NK::Attr && !cal->flag && cal->a->k == NK::Name && !lookup(cal->a->name)) {
            EnvRef where;
            Value m;
            if (findOuter(cal->a->name, where, m) && isKind(m, Kind::Module)) {
                auto* mod = as<ModuleObj>(m);
                auto it = mod->natives.find(cal->name);
                if (it != mod->natives.end()) return it->second;
                if (mod->env) if (auto* var = mod->env->find(cal->name)) return var->v;
            }
        }
        nope(cal, "wywołanie tego rodzaju (metoda obiektu / wyrażenie)");
    }
    LV call(Node* e) {
        if (LV fused; fusedQuery(e, fused)) return fused;
        Value fv = resolveCallee(e->a);
        std::vector<Node*> argn;
        for (Node* a : e->list) {
            if (a->k != NK::ArgPos) nope(e, "argumenty nazwane / rozpakowywane w @jit");
            argn.push_back(a->a);
        }
        std::string name;
        if (isKind(fv, Kind::Class)) name = as<ClassObj>(fv)->name;
        else if (isKind(fv, Kind::Builtin)) {
            if (JitEntry* je = entryOf(fv)) return userCall(entryFunction(je), argn, e);
            name = as<BuiltinObj>(fv)->name;
        } else if (isKind(fv, Kind::Function)) return userCall(as<FunctionObj>(fv), argn, e);
        else nope(e, "wywołanie obiektu typu " + tu.I.typeName(fv));
        return intrinsic(name, argn, e);
    }
    LV userCall(FunctionObj* f, const std::vector<Node*>& argn, Node* e) {
        if (!f->overloads.empty()) nope(e, "wywołanie funkcji przeciążonej '" + f->decl->name + "'");
        std::vector<LV> args;
        std::vector<JT> types;
        for (Node* a : argn) { args.push_back(expr(a)); types.push_back(args.back().t); }
        Fn* callee = tu.instance(f->decl, f->closure, types, e);
        if (tu.changed) throw NotCompilable{"LLVM: nowa specjalizacja funkcji po analizie", e->line};
        std::string c = "call " + std::string(llty(callee->ret)) + " @" + callee->cname + "(ptr " + F->ctx + ", ptr " + F->G;
        for (size_t i = 0; i < args.size(); i++) c += ", " + std::string(llty(callee->pt[i])) + " " + conv(args[i], callee->pt[i], e).v;
        c += ")";
        LV r;
        if (callee->ret == JT::Void) { ins(c); r.t = JT::Void; }
        else r = LV{val(c), callee->ret};
        checkErr();
        return r;
    }
    LV f2i(const std::string& x) {
        std::string lo = val("fcmp ogt double " + x + ", " + llDouble(-9.3e18));
        std::string hi = val("fcmp olt double " + x + ", " + llDouble(9.3e18));
        guard(val("xor i1 " + val("and i1 " + lo + ", " + hi) + ", true"), 4, "liczba poza zakresem i64");
        return LV{val("fptosi double " + x + " to i64"), JT::I64};
    }
    LV newMat(const std::string& r, const std::string& c, double fill) {
        std::string neg = val("or i1 " + val("icmp slt i64 " + r + ", 0") + ", " + val("icmp slt i64 " + c + ", 0"));
        guard(neg, 3, "wymiary nie mogą być ujemne");
        std::string out = alloca("%AxMat");
        ins("store %AxMat zeroinitializer, ptr " + out);
        std::string f = ctxField(3);
        ins("call void " + f + "(ptr " + F->ctx + ", i64 " + r + ", i64 " + c + ", double " + llDouble(fill) + ", ptr " + out + ")");
        std::string m = val("load %AxMat, ptr " + out);
        std::string h = val("extractvalue %AxMat " + m + ", 3");
        guard(val("icmp eq ptr " + h + ", null"), 6, "nie można utworzyć macierzy");
        return LV{m, JT::Mat};
    }
    LV intrinsic(const std::string& n, const std::vector<Node*>& argn, Node* e) {
        auto need = [&](size_t lo, size_t hi) { if (argn.size() < lo || argn.size() > hi) nope(e, "liczba argumentów " + n + "()"); };
        auto num = [&](size_t i) { LV x = expr(argn[i]); if (!isNum(x.t)) nope(e, "argument " + n + "() musi być liczbą"); return x; };
        if (n == "sqrt") {
            need(1, 1);
            std::string x = D(num(0), e);
            guard(val("fcmp olt double " + x + ", 0.0"), 3, "sqrt() z liczby ujemnej (w kodzie @jit nie ma liczb zespolonych)");
            return LV{val("call double @llvm.sqrt.f64(double " + x + ")"), JT::F64};
        }
        if (n == "fabs") { need(1, 1); return LV{val("call double @llvm.fabs.f64(double " + D(num(0), e) + ")"), JT::F64}; }
        if (n == "log" || n == "log10" || n == "log2") {
            need(1, n == "log" ? 2 : 1);
            auto lg = [&](const std::string& x, const char* nm) {
                guard(val("fcmp ole double " + x + ", 0.0"), 3, std::string(nm) + "() z liczby niedodatniej");
                return math1(math1Index(nm), x);
            };
            std::string x = D(num(0), e);
            if (n == "log" && argn.size() == 2) {
                std::string b = D(num(1), e);
                std::string lx = lg(x, "log"), lb = lg(b, "log");
                return LV{val("fdiv double " + lx + ", " + lb), JT::F64};
            }
            return LV{lg(x, n.c_str()), JT::F64};
        }
        int mi = math1Index(n);
        if (mi >= 0 && n != "floor" && n != "ceil" && n != "trunc") { need(1, 1); return LV{math1(mi, D(num(0), e)), JT::F64}; }
        if (n == "floor" || n == "ceil" || n == "trunc") {
            need(1, 1);
            LV x = num(0);
            if (x.t != JT::F64) return conv(x, JT::I64, e);
            return f2i(math1(mi, x.v));
        }
        if (n == "isnan") { need(1, 1); return LV{val("fcmp uno double " + D(num(0), e) + ", 0.0"), JT::Bool}; }
        if (n == "isinf" || n == "isfinite") {
            need(1, 1);
            std::string a = val("call double @llvm.fabs.f64(double " + D(num(0), e) + ")");
            if (n == "isinf") return LV{val("fcmp oeq double " + a + ", 0x7FF0000000000000"), JT::Bool};
            return LV{val("fcmp olt double " + a + ", 0x7FF0000000000000"), JT::Bool};
        }
        if (n == "degrees") { need(1, 1); std::string x = val("fmul double " + D(num(0), e) + ", " + llDouble(180.0)); return LV{val("fdiv double " + x + ", " + llDouble(3.14159265358979323846)), JT::F64}; }
        if (n == "radians") { need(1, 1); std::string x = val("fmul double " + D(num(0), e) + ", " + llDouble(3.14159265358979323846)); return LV{val("fdiv double " + x + ", " + llDouble(180.0)), JT::F64}; }
        if (n == "atan2" || n == "hypot" || n == "pow") {
            need(2, 2);
            std::string a = D(num(0), e), b = D(num(1), e);
            return LV{math2(n == "atan2" ? M2_ATAN2 : n == "hypot" ? M2_HYPOT : M2_POW, a, b), JT::F64};
        }
        if (n == "abs") {
            need(1, 1);
            LV x = num(0);
            if (x.t == JT::F64) return LV{val("call double @llvm.fabs.f64(double " + x.v + ")"), JT::F64};
            std::string v = conv(x, JT::I64, e).v;
            std::string ng = val("sub i64 0, " + v);
            return LV{val("select i1 " + val("icmp slt i64 " + v + ", 0") + ", i64 " + ng + ", i64 " + v), JT::I64};
        }
        if (n == "min" || n == "max") {
            if (argn.size() < 2) nope(e, n + "() w @jit wymaga co najmniej dwóch liczb");
            LV acc = num(0);
            for (size_t i = 1; i < argn.size(); i++) {
                LV b = num(i);
                JT t = unify(acc.t == JT::Bool ? JT::I64 : acc.t, b.t == JT::Bool ? JT::I64 : b.t, e);
                std::string x = conv(acc, t, e).v, y = conv(b, t, e).v;
                std::string c = t == JT::F64 ? val(std::string("fcmp ") + (n == "min" ? "olt" : "ogt") + " double " + y + ", " + x)
                                             : val(std::string("icmp ") + (n == "min" ? "slt" : "sgt") + " i64 " + y + ", " + x);
                acc = LV{val("select i1 " + c + ", " + llty(t) + " " + y + ", " + llty(t) + " " + x), t};
            }
            return acc;
        }
        if (n == "int") {
            need(1, 1);
            LV x = num(0);
            if (x.t == JT::F64) return f2i(x.v);
            return conv(x, JT::I64, e);
        }
        if (n == "float") { need(1, 1); return LV{D(num(0), e), JT::F64}; }
        if (n == "bool") { need(1, 1); return LV{truthy(num(0), e), JT::Bool}; }
        if (n == "len") {
            need(1, 1);
            LV x = expr(argn[0]);
            if (x.t == JT::Mat) return matLen(x);
            if (x.t == JT::ArrF || x.t == JT::ArrI) return LV{val("extractvalue %AxArr " + x.v + ", 1"), JT::I64};
            nope(e, "len() liczby");
        }
        if (n == "zeros" || n == "ones") {
            need(1, 2);
            if (parDepth >= 0) nope(e, n + "() wewnątrz parallel for");
            std::string r = conv(num(0), JT::I64, e).v;
            std::string c = argn.size() == 2 ? conv(num(1), JT::I64, e).v : r;
            return newMat(r, c, n == "ones" ? 1.0 : 0.0);
        }
        if (n == "assert") {
            need(1, 2);
            LV c = expr(argn[0], true);
            std::string msg = "asercja nie powiodła się";
            if (argn.size() == 2) { if (argn[1]->k != NK::Str || argn[1]->flag) nope(e, "komunikat assert musi być literałem tekstowym"); msg = argn[1]->s; }
            guard(val("xor i1 " + truthy(c, e) + ", true"), 7, pctEscape(msg));
            return LV{"", JT::Void};
        }
        nope(e, "funkcja '" + n + "' (w @jit dostępne: funkcje matematyczne, abs, min, max, len, int, float, zeros, ones, assert oraz funkcje typowane)");
    }
    LV matLen(const LV& m) {
        std::string r = val("extractvalue %AxMat " + m.v + ", 1"), c = val("extractvalue %AxMat " + m.v + ", 2");
        std::string vec = val("or i1 " + val("icmp eq i64 " + r + ", 1") + ", " + val("icmp eq i64 " + c + ", 1"));
        return LV{val("select i1 " + vec + ", i64 " + val("mul i64 " + r + ", " + c) + ", i64 " + r), JT::I64};
    }

    // ---- indeksowanie: wskaźnik na element (do odczytu i zapisu)
    std::string elemPtr(Node* e, JT& et) {
        LV base = expr(e->a);
        for (Node* k : e->list) if (k->k == NK::Slice) nope(e, "wycinki w @jit");
        if (base.t == JT::Mat) {
            std::string p;
            if (e->list.size() == 2) {
                std::string i = conv(expr(e->list[0]), JT::I64, e).v, j = conv(expr(e->list[1]), JT::I64, e).v;
                p = val("call ptr @ax_at2(ptr " + F->ctx + ", %AxMat " + base.v + ", i64 " + i + ", i64 " + j + ")");
            } else if (e->list.size() == 1) {
                std::string i = conv(expr(e->list[0]), JT::I64, e).v;
                p = val("call ptr @ax_at1(ptr " + F->ctx + ", %AxMat " + base.v + ", i64 " + i + ")");
            } else nope(e, "macierz ma 2 wymiary");
            if (tu.check) checkErr();
            et = JT::F64;
            return p;
        }
        if (base.t == JT::ArrF || base.t == JT::ArrI) {
            if (e->list.size() != 1) nope(e, "lista ma jeden indeks");
            std::string i = conv(expr(e->list[0]), JT::I64, e).v;
            std::string p = val("call ptr @ax_el(ptr " + F->ctx + ", %AxArr " + base.v + ", i64 " + i + ")");
            if (tu.check) checkErr();
            et = base.t == JT::ArrF ? JT::F64 : JT::I64;
            return p;
        }
        nope(e, "indeksowanie liczby");
    }

    // ---- wyrażenia
    LV expr(Node* e, bool cond = false) {
        LV r = expr0(e, cond);
        if (r.t == JT::None) nope(e, "nie można ustalić typu wyrażenia");
        return r;
    }
    LV expr0(Node* e, bool cond) {
        switch (e->k) {
            case NK::Int:
                if (e->s.compare(0, 4, "big:") == 0) nope(e, "liczba całkowita poza zakresem i64");
                return LV{std::to_string(e->ival), JT::I64, true, e->ival};
            case NK::Float:
                if (e->s == "i") nope(e, "liczby zespolone w @jit");
                if (e->s == "f32" || e->s == "f16" || e->s == "bf16") return LV{llDouble((double)(float)e->fval), JT::F64};
                return LV{llDouble(e->fval), JT::F64};
            case NK::True: return LV{"true", JT::Bool};
            case NK::False: return LV{"false", JT::Bool};
            case NK::Name: return nameRef(e);
            case NK::Unary: {
                LV a = expr(e->a);
                if (!isNum(a.t)) nope(e, "operator jednoargumentowy na macierzy / liście");
                if (e->op == OP_NEG) {
                    if (a.t == JT::F64) return LV{val("fneg double " + a.v), JT::F64};
                    return LV{val("sub i64 0, " + I(a, e)), JT::I64};
                }
                if (e->op == OP_POS) return a.t == JT::Bool ? conv(a, JT::I64, e) : a;
                if (a.t == JT::F64) nope(e, "operator '~' na liczbie zmiennoprzecinkowej");
                return LV{val("xor i64 " + I(a, e) + ", -1"), JT::I64};
            }
            case NK::Not: { LV a = expr(e->a, true); return LV{val("xor i1 " + truthy(a, e) + ", true"), JT::Bool}; }
            case NK::And: case NK::Or: {
                bool isAnd = e->k == NK::And;
                LV a = expr(e->a, cond);
                std::string ca = truthy(a, e);
                std::string from = F->cur, rhs = Lbl("sc"), end = Lbl("sce");
                if (isAnd) condbr(ca, rhs, end); else condbr(ca, end, rhs);
                label(rhs);
                LV b = expr(e->b, cond);
                std::string cb = truthy(b, e);
                std::string fromB = F->cur;
                br(end);
                label(end);
                return LV{val("phi i1 [ " + std::string(isAnd ? "false" : "true") + ", %" + from + " ], [ " + cb + ", %" + fromB + " ]"), JT::Bool};
            }
            case NK::Compare: {
                if (e->names.size() == 1) { LV l = expr(e->list[0]); LV r = expr(e->list[1]); return arith(e->names[0], l, r, e); }
                // łańcuch a < b < c: każdy operand obliczany raz, z przerwaniem po pierwszym fałszu
                std::string end = Lbl("cmpe");
                std::vector<std::pair<std::string, std::string>> incoming;
                LV prev = expr(e->list[0]);
                for (size_t i = 1; i < e->list.size(); i++) {
                    LV x = expr(e->list[i]);
                    std::string c = arith(e->names[i - 1], prev, x, e).v;
                    if (i + 1 == e->list.size()) { incoming.emplace_back(c, F->cur); br(end); break; }
                    std::string nx = Lbl("cmpn");
                    incoming.emplace_back("false", F->cur);
                    condbr(c, nx, end);
                    label(nx);
                    prev = x;
                }
                label(end);
                std::string phi = "phi i1 ";
                for (size_t i = 0; i < incoming.size(); i++) phi += (i ? ", [ " : "[ ") + incoming[i].first + ", %" + incoming[i].second + " ]";
                return LV{val(phi), JT::Bool};
            }
            case NK::Binary: { LV l = expr(e->a); LV r = expr(e->b); return arith(e->op, l, r, e); }   // kolejność: lewy, potem prawy
            case NK::Ternary: {
                LV c = expr(e->b, true);
                std::string ct = truthy(c, e);
                std::string la = Lbl("ta"), lb = Lbl("tb"), end = Lbl("te");
                // typ wyniku: jak w Gen (unifikacja obu gałęzi) — ustalany przez suchą analizę gałęzi
                JT t = unify(typeOf(e->a), typeOf(e->c), e);
                condbr(ct, la, lb);
                label(la);
                LV a = conv(expr(e->a), t, e);
                std::string fa = F->cur;
                br(end);
                label(lb);
                LV b = conv(expr(e->c), t, e);
                std::string fb = F->cur;
                br(end);
                label(end);
                return LV{val("phi " + std::string(llty(t)) + " [ " + a.v + ", %" + fa + " ], [ " + b.v + ", %" + fb + " ]"), t};
            }
            case NK::Call: return call(e);
            case NK::Index: { JT et; std::string p = elemPtr(e, et); return LV{val("load " + std::string(llty(et)) + ", ptr " + p), et}; }
            case NK::Attr: {
                if (e->flag) nope(e, "operator '?.'");
                if (e->a->k == NK::Name && !lookup(e->a->name)) {
                    EnvRef where;
                    Value m;
                    if (findOuter(e->a->name, where, m) && isKind(m, Kind::Module)) {
                        auto* mod = as<ModuleObj>(m);
                        auto it = mod->natives.find(e->name);
                        if (it != mod->natives.end() && it->second.isFloat()) return LV{llDouble(it->second.f), JT::F64};
                        if (it != mod->natives.end() && it->second.isInt()) return LV{std::to_string(it->second.i), JT::I64, true, it->second.i};
                        nope(e, "atrybut modułu '" + nameOf(e->name) + "'");
                    }
                }
                LV b = expr(e->a);
                const std::string& an = nameOf(e->name);
                if (b.t == JT::Mat) {
                    if (an == "rows") return LV{val("extractvalue %AxMat " + b.v + ", 1"), JT::I64};
                    if (an == "cols") return LV{val("extractvalue %AxMat " + b.v + ", 2"), JT::I64};
                    if (an == "size") return LV{val("mul i64 " + val("extractvalue %AxMat " + b.v + ", 1") + ", " + val("extractvalue %AxMat " + b.v + ", 2")), JT::I64};
                }
                nope(e, "atrybut '" + an + "'");
            }
            default: break;
        }
        nope(e, "konstrukcja nieobsługiwana w kodzie natywnym (teksty, obiekty, kolekcje dynamiczne, lambdy...)");
    }

    // Typ wyrażenia bez generowania kodu: emisja do odrzuconego bufora (stan generatora przywracany).
    JT typeOf(Node* e) {
        LLFn saved = *F;
        auto savedScopes = scopes;
        auto savedStrs = strs;
        std::string savedConsts = consts;
        JT t = expr(e).t;
        *F = saved;
        scopes = savedScopes;
        strs = savedStrs;
        consts = savedConsts;
        return t;
    }

    // ---- fuzja zapytań (etap 3): xs.where(...).select(...).sum() -> jedna pętla bez obiektów pośrednich
    bool fusedQuery(Node* e, LV& out);

    // ---- instrukcje
    void assignName(Node* site, int name, LV rhs, Node* at) {
        LVar* v = lookup(name);
        if (!v) v = declare(site, name);
        else if (parDepth >= 0 && v->scopeDepth < parDepth && !reductions.count(v) && !isParLocal(v))
            nope(at, "zapis do zmiennej współdzielonej '" + nameOf(name) + "' w parallel for (użyj reduce(...) albo zapisu do elementu macierzy)");
        LV x = withRange(conv(rhs, v->t, at), v->t, v->rg);
        storeVar(v, x);
    }
    bool isParLocal(LVar* v) {   // zmienna zadeklarowana wewnątrz ciała parallel for (slot w funkcji ciała)
        if (!F->isBody) return false;
        for (size_t i = (size_t)std::max(parDepth, 0); i < scopes.size(); i++)
            for (auto& kv : scopes[i]) if (kv.second == v) return true;
        return false;
    }
    void assignTarget(Node* site, Node* t, const LV& rhs) {
        if (t->k == NK::Name) { assignName(site, t->name, rhs, t); return; }
        if (t->k == NK::Index) {
            JT et;
            std::string p = elemPtr(t, et);
            ins("store " + std::string(llty(et)) + " " + conv(rhs, et, t).v + ", ptr " + p);
            return;
        }
        nope(t, "cel przypisania (w @jit: zmienna albo element macierzy / listy)");
    }
    void block(Node* b, bool scoped = true) {
        if (scoped) scopes.emplace_back();
        for (Node* s : b->list) stmt(s);
        if (scoped) scopes.pop_back();
    }

    struct LRange { int kind = 0; LV lo, st, n, hi, arr; JT elem = JT::I64; };   // kind: 0 int, 1 float, 2 lista
    JT chainType(Node* e, Node* src, const std::vector<Node*>& stages, const LRange& r, const LV& mat);
    LRange rangeOf(Node* it, Node* at) {
        LRange r;
        if (it->k == NK::Range) {
            if (!it->flag) nope(at, "zakres bez końca");
            LV a = expr(it->a), b = expr(it->b);
            LV s = it->c ? expr(it->c) : LV{"1", JT::I64, true, 1};
            for (auto* x : {&a, &b, &s}) if (!isNum(x->t)) nope(at, "granice zakresu muszą być liczbami");
            if (a.t == JT::F64 || b.t == JT::F64 || s.t == JT::F64) {
                r.kind = 1; r.elem = JT::F64;
                r.lo = conv(a, JT::F64, at); r.hi = conv(b, JT::F64, at); r.st = conv(s, JT::F64, at);
                r.n = LV{val("call i64 @ax_frange_n(ptr " + F->ctx + ", double " + r.lo.v + ", double " + r.hi.v + ", double " + r.st.v + ")"), JT::I64};
                checkErr();
                return r;
            }
            r.lo = conv(a, JT::I64, at); r.st = conv(s, JT::I64, at);
            LV hi = conv(b, JT::I64, at);
            r.n = LV{val("call i64 @ax_count_incl(ptr " + F->ctx + ", i64 " + r.lo.v + ", i64 " + hi.v + ", i64 " + r.st.v + ")"), JT::I64};
            checkErr();
            return r;
        }
        if (it->k == NK::Call && it->a->k == NK::Name && nameOf(it->a->name) == "range" && !lookup(it->a->name)) {
            Value rv = resolveCallee(it->a);
            if (!isKind(rv, Kind::Class) || as<ClassObj>(rv)->name != "range") nope(at, "range przesłonięte przez inną nazwę");
            std::vector<LV> as_;
            for (Node* a : it->list) { if (a->k != NK::ArgPos) nope(at, "argumenty range()"); as_.push_back(conv(expr(a->a), JT::I64, at)); }
            if (as_.empty() || as_.size() > 3) nope(at, "argumenty range()");
            r.lo = as_.size() == 1 ? LV{"0", JT::I64} : as_[0];
            r.st = as_.size() == 3 ? as_[2] : LV{"1", JT::I64};
            LV hi = as_.size() == 1 ? as_[0] : as_[1];
            r.n = LV{val("call i64 @ax_count_excl(ptr " + F->ctx + ", i64 " + r.lo.v + ", i64 " + hi.v + ", i64 " + r.st.v + ")"), JT::I64};
            checkErr();
            return r;
        }
        LV x = expr(it);
        if (x.t == JT::ArrF || x.t == JT::ArrI) {
            r.kind = 2; r.arr = x; r.elem = x.t == JT::ArrF ? JT::F64 : JT::I64;
            r.n = LV{val("extractvalue %AxArr " + x.v + ", 1"), JT::I64};
            return r;
        }
        nope(at, "pętla for po tym typie (w @jit: zakresy 'a to b', range(...) i listy liczb)");
    }
    LV loopValue(const LRange& r, const std::string& k) {
        if (r.kind == 2) {
            std::string p = val("extractvalue %AxArr " + r.arr.v + ", 0");
            std::string ep = val("getelementptr " + std::string(llty(r.elem)) + ", ptr " + p + ", i64 " + k);
            return LV{val("load " + std::string(llty(r.elem)) + ", ptr " + ep), r.elem};
        }
        if (r.kind == 1) return LV{val("call double @ax_frange_x(double " + r.lo.v + ", double " + r.hi.v + ", double " + r.st.v + ", i64 " + k + ", i64 " + r.n.v + ")"), JT::F64};
        return LV{val("add i64 " + r.lo.v + ", " + val("mul i64 " + k + ", " + r.st.v)), JT::I64};
    }

    // pętla po k z zakresu [k0, k1): body(kv) generuje treść; zwraca po wyjściu z pętli
    template <class Body> void countedLoop(const std::string& k0, const std::string& k1, Body body, bool loopStack = true) {
        std::string k = alloca("i64");
        ins("store i64 " + k0 + ", ptr " + k);
        std::string lc = Lbl("for"), lb = Lbl("body"), li = Lbl("next"), le = Lbl("end");
        place(lc);
        std::string kv = val("load i64, ptr " + k);
        condbr(val("icmp slt i64 " + kv + ", " + k1), lb, le);
        label(lb);
        if (loopStack) F->loops.emplace_back(li, le);
        body(kv);
        if (loopStack) F->loops.pop_back();
        place(li);
        std::string kn = val("add i64 " + val("load i64, ptr " + k) + ", 1");
        ins("store i64 " + kn + ", ptr " + k);
        br(lc);
        label(le);
    }

    void forStmt(Node* s) {
        if (s->name >= 0) nope(s, "etykiety pętli w @jit");
        if (s->d) nope(s, "for ... else w @jit");
        if (s->a->k != NK::Name) nope(s, "rozpakowanie w nagłówku for");
        scopes.emplace_back();
        LRange r = rangeOf(s->b, s);
        if (!s->flag) {
            countedLoop("0", r.n.v, [&](const std::string& kv) {
                scopes.emplace_back();
                LVar* v = declare(s, s->a->name);
                storeVar(v, conv(loopValue(r, kv), v->t, s));
                loopDepth++;
                block(s->c);
                loopDepth--;
                scopes.pop_back();
            });
        } else parallelFor(s, r);
        scopes.pop_back();
    }

    std::string identity(const std::string& rop, JT t, Node* s) {
        bool f = t == JT::F64;
        if (rop == "+" || rop == "|" || rop == "xor" || rop == "or") return f ? "0.0" : t == JT::Bool ? "false" : "0";
        if (rop == "*") return f ? llDouble(1.0) : t == JT::Bool ? "true" : "1";
        if (rop == "and") return t == JT::Bool ? "true" : "1";
        if (rop == "&") return t == JT::Bool ? "true" : "-1";
        if (rop == "min") return f ? "0x7FF0000000000000" : t == JT::Bool ? "true" : "9223372036854775807";
        if (rop == "max") return f ? "0xFFF0000000000000" : t == JT::Bool ? "false" : "-9223372036854775808";
        nope(s, "operator redukcji '" + rop + "'");
    }
    // o (typ t) połączone z x (typ magazynu: double albo i64)
    std::string combine(const std::string& rop, JT t, const std::string& o, const std::string& x) {
        if (t == JT::F64) {
            if (rop == "+") return val("fadd double " + o + ", " + x);
            if (rop == "*") return val("fmul double " + o + ", " + x);
            if (rop == "min") return val("select i1 " + val("fcmp olt double " + x + ", " + o) + ", double " + x + ", double " + o);
            if (rop == "max") return val("select i1 " + val("fcmp ogt double " + x + ", " + o) + ", double " + x + ", double " + o);
            if (rop == "and" || rop == "or") {
                std::string a = val("fcmp une double " + o + ", 0.0"), b = val("fcmp une double " + x + ", 0.0");
                return val("uitofp i1 " + val(std::string(rop == "and" ? "and" : "or") + " i1 " + a + ", " + b) + " to double");
            }
            throw NotCompilable{"LLVM: operator redukcji '" + rop + "' dla liczb zmiennoprzecinkowych", 0};
        }
        std::string oi = t == JT::Bool ? val("zext i1 " + o + " to i64") : o;
        std::string r;
        if (rop == "+") r = val("add i64 " + oi + ", " + x);
        else if (rop == "*") r = val("mul i64 " + oi + ", " + x);
        else if (rop == "min") r = val("select i1 " + val("icmp slt i64 " + x + ", " + oi) + ", i64 " + x + ", i64 " + oi);
        else if (rop == "max") r = val("select i1 " + val("icmp sgt i64 " + x + ", " + oi) + ", i64 " + x + ", i64 " + oi);
        else if (rop == "and" || rop == "or") {
            std::string a = val("icmp ne i64 " + oi + ", 0"), b = val("icmp ne i64 " + x + ", 0");
            r = val("zext i1 " + val(std::string(rop == "and" ? "and" : "or") + " i1 " + a + ", " + b) + " to i64");
        } else if (rop == "&") r = val("and i64 " + oi + ", " + x);
        else if (rop == "|") r = val("or i64 " + oi + ", " + x);
        else r = val("xor i64 " + oi + ", " + x);
        return t == JT::Bool ? val("icmp ne i64 " + r + ", 0") : r;
    }

    // parallel for: ciało wydzielone do osobnej funkcji, wykonywanej przez pulę wątków hosta (ctx->parfor).
    // Zmienne funkcji są przekazywane przez wskaźniki w tablicy env; redukcje mają kopię na fragment.
    void parallelFor(Node* s, const LRange& r) {
        if (parDepth >= 0) nope(s, "zagnieżdżone parallel for");
        const std::string& rop = s->s;
        struct Red { int name; LVar* outer; LVar* shadow; std::string store; JT st; };
        std::vector<Red> reds;
        for (int nm : s->names) {
            LVar* o = lookup(nm);
            if (!o) nope(s, "zmienna redukcji '" + nameOf(nm) + "' musi być zdefiniowana przed pętlą");
            if (!isNum(o->t)) nope(s, "zmienna redukcji musi być liczbą");
            JT st = o->t == JT::F64 ? JT::F64 : JT::I64;
            reds.push_back(Red{nm, o, nullptr, alloca(std::string("[64 x ") + llty(st) + "]"), st});
        }
        std::string Tn = val("call i32 " + ctxField(5) + "(ptr " + F->ctx + ", i64 " + r.n.v + ")");
        std::string T64 = val("sext i32 " + Tn + " to i64");
        for (auto& rd : reds) {
            std::string idv = identity(rop, rd.st, s);
            countedLoop("0", T64, [&](const std::string& t) {
                std::string p = val("getelementptr " + std::string(llty(rd.st)) + ", ptr " + rd.store + ", i64 " + t);
                ins("store " + std::string(llty(rd.st)) + " " + idv + ", ptr " + p);
            }, false);
        }
        // wartości zakresu: przez pamięć (env)
        auto spill = [&](const LV& x) { std::string p = alloca(llty(x.t)); ins("store " + std::string(llty(x.t)) + " " + x.v + ", ptr " + p); return p; };
        std::vector<std::string> extra;
        std::string pLo, pSt, pN = spill(r.n), pHi, pArr;
        if (r.kind == 2) pArr = spill(r.arr);
        else { pLo = spill(r.lo); pSt = spill(r.st); if (r.kind == 1) pHi = spill(r.hi); }
        std::vector<LVar*> parentOrder = F->order;
        std::map<LVar*, std::string> parentSlots = F->slot;
        size_t nenv = 2 + parentOrder.size() + 5 + reds.size();
        std::string env = alloca("[" + std::to_string(nenv) + " x ptr]");
        auto envStore = [&](size_t i, const std::string& p) {
            std::string q = val("getelementptr ptr, ptr " + env + ", i64 " + std::to_string(i));
            ins("store ptr " + p + ", ptr " + q);
        };
        envStore(0, F->ctx);
        envStore(1, F->G);
        for (size_t i = 0; i < parentOrder.size(); i++) envStore(2 + i, parentSlots[parentOrder[i]]);
        size_t xb = 2 + parentOrder.size();
        const std::string* xs[5] = {&pLo, &pSt, &pN, &pHi, &pArr};
        for (size_t i = 0; i < 5; i++) envStore(xb + i, xs[i]->empty() ? "null" : *xs[i]);
        for (size_t i = 0; i < reds.size(); i++) envStore(xb + 5 + i, reds[i].store);

        // ---- funkcja ciała
        std::string bodyName = fn->cname + ".par" + std::to_string(bodies++);
        LLFn body;
        body.isBody = true;
        body.ctx = "%bctx";
        body.G = "%bG";
        LLFn* parent = F;
        F = &body;
        auto envLoad = [&](size_t i) {
            std::string q = val("getelementptr ptr, ptr %env, i64 " + std::to_string(i));
            return val("load ptr, ptr " + q);
        };
        ins("%bctx = load ptr, ptr %env");
        { std::string q = val("getelementptr ptr, ptr %env, i64 1"); ins("%bG = load ptr, ptr " + q); }
        for (size_t i = 0; i < parentOrder.size(); i++) body.slot[parentOrder[i]] = envLoad(2 + i);
        LRange br_ = r;
        auto reload = [&](size_t i, JT t) { return LV{val("load " + std::string(llty(t)) + ", ptr " + envLoad(xb + i)), t}; };
        br_.n = reload(2, JT::I64);
        if (r.kind == 2) br_.arr = reload(4, r.arr.t);
        else { br_.lo = reload(0, r.lo.t); br_.st = reload(1, r.st.t); if (r.kind == 1) br_.hi = reload(3, JT::F64); }
        std::vector<std::string> stores;
        for (size_t i = 0; i < reds.size(); i++) stores.push_back(envLoad(xb + 5 + i));

        int savedPar = parDepth, savedLoop = parLoopDepth;
        scopes.emplace_back();
        parDepth = (int)scopes.size() - 1;
        parLoopDepth = loopDepth;
        for (size_t i = 0; i < reds.size(); i++) {
            auto& sl = fn->vars[{s, -2 - (int)i}];
            if (!sl) throw NotCompilable{"LLVM: zmienna redukcji poza analizą", s->line};
            reds[i].shadow = sl.get();
            scopes.back()[reds[i].name] = sl.get();
            reductions.insert(sl.get());
            storeVar(sl.get(), LV{identity(rop, sl->t, s), sl->t});
        }
        countedLoop("%k0", "%k1", [&](const std::string& kv) {
            scopes.emplace_back();
            LVar* v = declare(s, s->a->name);
            storeVar(v, conv(loopValue(br_, kv), v->t, s));
            loopDepth++;
            block(s->c);
            loopDepth--;
            scopes.pop_back();
        });
        std::string chunk = val("sext i32 %chunk to i64");
        for (size_t i = 0; i < reds.size(); i++) {
            LV x = loadVar(reds[i].shadow);
            std::string sv = reds[i].st == JT::F64 ? conv(x, JT::F64, s).v : (x.t == JT::Bool ? conv(x, JT::I64, s).v : x.v);
            std::string p = val("getelementptr " + std::string(llty(reds[i].st)) + ", ptr " + stores[i] + ", i64 " + chunk);
            ins("store " + std::string(llty(reds[i].st)) + " " + sv + ", ptr " + p);
            reductions.erase(reds[i].shadow);
        }
        ins("ret void");
        F->term = true;
        scopes.pop_back();
        parDepth = savedPar;
        parLoopDepth = savedLoop;
        funcs += "define internal void @" + bodyName + "(ptr %env, i64 %k0, i64 %k1, i32 %chunk) nounwind {\nentry:\n" + body.allocas + body.code +
                 "unwind:\n  ret void\n}\n\n";
        F = parent;

        ins("call void " + ctxField(6) + "(ptr " + F->ctx + ", i64 " + r.n.v + ", i32 " + Tn + ", ptr @" + bodyName + ", ptr " + env + ")");
        checkErr();
        for (auto& rd : reds) {
            countedLoop("0", T64, [&](const std::string& t) {
                std::string p = val("getelementptr " + std::string(llty(rd.st)) + ", ptr " + rd.store + ", i64 " + t);
                std::string x = val("load " + std::string(llty(rd.st)) + ", ptr " + p);
                LV o = loadVar(rd.outer);
                storeVar(rd.outer, LV{combine(rop, rd.outer->t, o.v, x), rd.outer->t});
            }, false);
        }
    }

    void stmt(Node* s) {
        switch (s->k) {
            case NK::Pass: return;
            case NK::ExprStmt: expr0(s->a, false); return;
            case NK::Assign: {
                if (s->list.size() == 1 && (s->list[0]->k == NK::Tuple || s->list[0]->k == NK::List)) {
                    Node* tg = s->list[0];
                    if (s->a->k != NK::Tuple || s->a->list.size() != tg->list.size()) nope(s, "rozpakowanie wartości (w @jit tylko (a, b) = (x, y))");
                    std::vector<LV> vals;
                    for (Node* v : s->a->list) vals.push_back(expr(v));
                    for (size_t i = 0; i < tg->list.size(); i++) assignTarget(s, tg->list[i], vals[i]);
                    return;
                }
                LV v = expr(s->a);
                for (Node* t : s->list) assignTarget(s, t, v);
                return;
            }
            case NK::AugAssign: {
                if (s->a->k == NK::Name) {
                    LV cur = nameRef(s->a);
                    assignName(s, s->a->name, arith(s->op, cur, expr(s->b), s), s);
                    return;
                }
                if (s->a->k == NK::Index) {
                    JT et;
                    std::string p = elemPtr(s->a, et);
                    LV rhs = expr(s->b);
                    LV cur{val("load " + std::string(llty(et)) + ", ptr " + p), et};
                    ins("store " + std::string(llty(et)) + " " + conv(arith(s->op, cur, rhs, s), et, s).v + ", ptr " + p);
                    return;
                }
                nope(s, "cel przypisania złożonego");
            }
            case NK::Decl: {
                JT t = JT::None;
                Rng rg;
                if (!typeFromNode(s->type, t, rg)) nope(s, "typ zmiennej '" + nameOf(s->name) + "'");
                if (t == JT::ArrF || t == JT::ArrI) nope(s, "lokalna lista w @jit (listy tylko jako parametry)");
                LV init;
                if (s->a) init = withRange(conv(expr(s->a), t, s), t, rg);
                else if (t == JT::Mat) nope(s, "deklaracja macierzy bez wartości");
                else init = LV{llZero(t), t};
                LVar* v = declare(s, s->name);
                storeVar(v, init);
                return;
            }
            case NK::Return: {
                if (parDepth >= 0) nope(s, "return wewnątrz parallel for");
                if (!s->a) { ins(fn->ret == JT::Void ? "ret void" : "ret " + std::string(llty(fn->ret)) + " " + llZero(fn->ret)); F->term = true; return; }
                LV v = expr(s->a);
                if (fn->ret == JT::Void) nope(s, "wartość zwracana z funkcji typu none");
                LV x = withRange(conv(v, fn->ret, s), fn->ret, fn->retFixed ? fn->retRg : Rng{});
                ins("ret " + std::string(llty(fn->ret)) + " " + x.v);
                F->term = true;
                return;
            }
            case NK::If: {
                std::string end = Lbl("ifend");
                for (size_t i = 0; i < s->list.size(); i++) {
                    LV c = expr(s->list[i], true);
                    std::string th = Lbl("then"), el = Lbl("else");
                    condbr(truthy(c, s), th, el);
                    label(th);
                    block(s->list2[i]);
                    br(end);
                    label(el);
                }
                if (s->c) block(s->c);
                place(end);
                return;
            }
            case NK::While: {
                if (s->name >= 0 || s->c) nope(s, "etykieta / else przy while w @jit");
                std::string lc = Lbl("while"), lb = Lbl("wbody"), le = Lbl("wend");
                place(lc);
                LV c = expr(s->a, true);
                condbr(truthy(c, s), lb, le);
                label(lb);
                F->loops.emplace_back(lc, le);
                loopDepth++;
                block(s->b);
                loopDepth--;
                F->loops.pop_back();
                br(lc);
                label(le);
                return;
            }
            case NK::For: forStmt(s); return;
            case NK::Break: case NK::Continue:
                if (s->name >= 0) nope(s, "break / continue z etykietą");
                if (F->loops.empty()) nope(s, "break / continue poza pętlą");
                if (parDepth >= 0 && loopDepth == parLoopDepth + 1 && s->k == NK::Break) nope(s, "break wewnątrz parallel for");
                br(s->k == NK::Break ? F->loops.back().second : F->loops.back().first);
                return;
            case NK::Block: block(s); return;
            case NK::Raise: {
                Node* c = s->a;
                if (!c || s->b || c->k != NK::Call || c->a->k != NK::Name || c->list.size() > 1) nope(s, "raise tej postaci (w @jit: raise Typ(\"komunikat\"))");
                int kind = errorKind(nameOf(c->a->name));
                if (!kind) nope(s, "wyjątek typu " + nameOf(c->a->name) + " w @jit");
                std::string msg;
                if (c->list.size() == 1) {
                    Node* a = c->list[0];
                    if (a->k != NK::ArgPos || a->a->k != NK::Str || a->a->flag) nope(s, "komunikat wyjątku musi być literałem tekstowym");
                    msg = a->a->s;
                }
                raiseNow(kind, pctEscape(msg));
                return;
            }
            default: break;
        }
        nope(s, "instrukcja nieobsługiwana w kodzie natywnym (try, with, match, klasy, funkcje zagnieżdżone...)");
    }

    void function(Fn& f) {
        fn = &f;
        LLFn st;
        st.ret = f.ret;
        F = &st;
        scopes.clear();
        scopes.emplace_back();
        bodies = 0;
        parDepth = -1; loopDepth = 0; parLoopDepth = -1;
        FuncDecl* d = f.d;
        for (size_t i = 0; i < d->params.size(); i++) {
            LVar* v = declare(nullptr, d->params[i].name);
            LV p{"%p" + std::to_string(i), f.pt[i]};
            storeVar(v, withRange(conv(p, v->t, d->body), v->t, v->rg));
        }
        if (d->exprBody) {
            LV v = expr(d->body);
            if (f.ret == JT::Void) ins("ret void");
            else ins("ret " + std::string(llty(f.ret)) + " " + withRange(conv(v, f.ret, d->body), f.ret, f.retFixed ? f.retRg : Rng{}).v);
            F->term = true;
        } else {
            block(d->body, false);
            if (f.ret == JT::Void) { ins("ret void"); F->term = true; }
            else raiseNow(5, pctEscape("funkcja '" + d->name + "' nie zwróciła wartości"));
        }
        std::string sig = "define internal " + std::string(llty(f.ret)) + " @" + f.cname + "(ptr %ctx, ptr %G";
        for (size_t i = 0; i < f.pt.size(); i++) sig += ", " + std::string(llty(f.pt[i])) + " %p" + std::to_string(i);
        sig += ") nounwind";
        if (f.forceInline) sig += " alwaysinline";
        std::string unwind = "unwind:\n  " + (f.ret == JT::Void ? std::string("ret void") : "ret " + std::string(llty(f.ret)) + " " + llZero(f.ret)) + "\n";
        funcs += sig + " {\nentry:\n" + st.allocas + st.code + unwind + "}\n\n";
        F = nullptr;
    }

    // funkcje pomocnicze modułu (zakresy, indeksy, potęga, przesunięcia)
    void emitHelpers(bool check) {
        int rn = 0;
        auto R = [&](int kind, const std::string& msg, const std::string& a = "0") {
            std::string k = std::to_string(rn++);
            return "  %rf" + k + " = getelementptr %AxCtx, ptr %ctx, i32 0, i32 4\n  %rfp" + k + " = load ptr, ptr %rf" + k + "\n  call void %rfp" + k +
                   "(ptr %ctx, i32 " + std::to_string(kind) + ", ptr " + S(msg) + ", i64 " + a + ")\n";
        };
        std::string h;
        h += "define internal i64 @ax_ipow(ptr %ctx, i64 %b, i64 %e) nounwind alwaysinline {\nentry:\n  %neg = icmp slt i64 %e, 0\n  br i1 %neg, label %err, label %loop\nerr:\n" +
             R(3, "ujemny wykładnik całkowity w kodzie @jit (użyj wykładnika float)") +
             "  ret i64 0\nloop:\n  %r = phi i64 [ 1, %entry ], [ %r2, %body ]\n  %bb = phi i64 [ %b, %entry ], [ %b2, %body ]\n  %ee = phi i64 [ %e, %entry ], [ %e2, %body ]\n"
             "  %done = icmp sle i64 %ee, 0\n  br i1 %done, label %exit, label %body\nbody:\n  %bit = and i64 %ee, 1\n  %odd = icmp ne i64 %bit, 0\n  %rm = mul i64 %r, %bb\n"
             "  %r2 = select i1 %odd, i64 %rm, i64 %r\n  %e2 = ashr i64 %ee, 1\n  %nz = icmp ne i64 %e2, 0\n  %bsq = mul i64 %bb, %bb\n  %b2 = select i1 %nz, i64 %bsq, i64 %bb\n"
             "  br label %loop\nexit:\n  ret i64 %r\n}\n\n";
        h += "define internal i64 @ax_shl(ptr %ctx, i64 %a, i64 %b) nounwind alwaysinline {\nentry:\n  %neg = icmp slt i64 %b, 0\n  br i1 %neg, label %err, label %ok\nerr:\n" +
             R(3, "ujemne przesunięcie") + "  ret i64 0\nok:\n  %big = icmp sge i64 %b, 64\n  %s = shl i64 %a, %b\n  %r = select i1 %big, i64 0, i64 %s\n  ret i64 %r\n}\n\n";
        h += "define internal i64 @ax_shr(ptr %ctx, i64 %a, i64 %b) nounwind alwaysinline {\nentry:\n  %neg = icmp slt i64 %b, 0\n  br i1 %neg, label %err, label %ok\nerr:\n" +
             R(3, "ujemne przesunięcie") + "  ret i64 0\nok:\n  %big = icmp sge i64 %b, 64\n  %s = ashr i64 %a, %b\n  %an = icmp slt i64 %a, 0\n  %f = select i1 %an, i64 -1, i64 0\n"
             "  %r = select i1 %big, i64 %f, i64 %s\n  ret i64 %r\n}\n\n";
        h += "define internal i64 @ax_count_incl(ptr %ctx, i64 %lo, i64 %hi, i64 %st) nounwind alwaysinline {\nentry:\n  %z = icmp eq i64 %st, 0\n  br i1 %z, label %err, label %ok\nerr:\n" +
             R(3, "krok zakresu nie może być zerem") +
             "  ret i64 0\nok:\n  %pos = icmp sgt i64 %st, 0\n  br i1 %pos, label %p, label %n\n"
             "p:\n  %c1 = icmp sge i64 %hi, %lo\n  %d1 = sub i64 %hi, %lo\n  %q1 = sdiv i64 %d1, %st\n  %r1 = add i64 %q1, 1\n  %v1 = select i1 %c1, i64 %r1, i64 0\n  ret i64 %v1\n"
             "n:\n  %c2 = icmp sge i64 %lo, %hi\n  %d2 = sub i64 %lo, %hi\n  %ms = sub i64 0, %st\n  %q2 = sdiv i64 %d2, %ms\n  %r2 = add i64 %q2, 1\n  %v2 = select i1 %c2, i64 %r2, i64 0\n  ret i64 %v2\n}\n\n";
        h += "define internal i64 @ax_count_excl(ptr %ctx, i64 %lo, i64 %hi, i64 %st) nounwind alwaysinline {\nentry:\n  %z = icmp eq i64 %st, 0\n  br i1 %z, label %err, label %ok\nerr:\n" +
             R(3, "range(): krok nie może być zerem") +
             "  ret i64 0\nok:\n  %pos = icmp sgt i64 %st, 0\n  br i1 %pos, label %p, label %n\n"
             "p:\n  %c1 = icmp sgt i64 %hi, %lo\n  %d1 = sub i64 %hi, %lo\n  %e1 = add i64 %d1, %st\n  %f1 = sub i64 %e1, 1\n  %q1 = sdiv i64 %f1, %st\n  %v1 = select i1 %c1, i64 %q1, i64 0\n  ret i64 %v1\n"
             "n:\n  %c2 = icmp sgt i64 %lo, %hi\n  %d2 = sub i64 %lo, %hi\n  %e2 = sub i64 %d2, %st\n  %f2 = sub i64 %e2, 1\n  %ms = sub i64 0, %st\n  %q2 = sdiv i64 %f2, %ms\n  %v2 = select i1 %c2, i64 %q2, i64 0\n  ret i64 %v2\n}\n\n";
        // zakres zmiennoprzecinkowy: tolerancja jak w interpreterze (ax_frange_tol)
        h += "define internal double @ax_frange_tol(double %lo, double %hi, double %s) nounwind alwaysinline {\nentry:\n"
             "  %a = call double @llvm.fabs.f64(double %lo)\n  %b = call double @llvm.fabs.f64(double %hi)\n  %m = call double @llvm.maxnum.f64(double %a, double %b)\n"
             "  %x = fmul double " + llDouble(3 * 2.220446049250313e-16) + ", %m\n  %as = call double @llvm.fabs.f64(double %s)\n  %y = fdiv double %x, %as\n"
             "  %r = fadd double %y, " + llDouble(1e-10) + "\n  ret double %r\n}\n\n";
        h += "define internal i64 @ax_frange_n(ptr %ctx, double %lo, double %hi, double %s) nounwind alwaysinline {\nentry:\n  %z = fcmp oeq double %s, 0.0\n  br i1 %z, label %err, label %ok\nerr:\n" +
             R(3, "krok zakresu nie może być zerem") +
             "  ret i64 0\nok:\n  %d = fsub double %hi, %lo\n  %q = fdiv double %d, %s\n  %tol = call double @ax_frange_tol(double %lo, double %hi, double %s)\n"
             "  %nt = fneg double %tol\n  %empty = fcmp olt double %q, %nt\n  br i1 %empty, label %zero, label %cnt\nzero:\n  ret i64 0\n"
             "cnt:\n  %qt = fadd double %q, %tol\n  %ft = getelementptr %AxCtx, ptr %ctx, i32 0, i32 7\n  %tab = load ptr, ptr %ft\n"
             "  %fp = getelementptr ptr, ptr %tab, i64 13\n  %floor = load ptr, ptr %fp\n  %fl = call double %floor(double %qt)\n"
             "  %n = fptosi double %fl to i64\n  %r = add i64 %n, 1\n  ret i64 %r\n}\n\n";
        h += "define internal double @ax_frange_x(double %lo, double %hi, double %s, i64 %k, i64 %n) nounwind alwaysinline {\nentry:\n"
             "  %kf = sitofp i64 %k to double\n  %ks = fmul double %kf, %s\n  %x = fadd double %lo, %ks\n  %n1 = sub i64 %n, 1\n  %last = icmp eq i64 %k, %n1\n"
             "  br i1 %last, label %chk, label %done\nchk:\n  %dx = fsub double %x, %hi\n  %adx = call double @llvm.fabs.f64(double %dx)\n"
             "  %tol = call double @ax_frange_tol(double %lo, double %hi, double %s)\n  %as = call double @llvm.fabs.f64(double %s)\n  %lim = fmul double %tol, %as\n"
             "  %near = fcmp ole double %adx, %lim\n  %v = select i1 %near, double %hi, double %x\n  ret double %v\ndone:\n  ret double %x\n}\n\n";
        if (check) {
            h += "define internal ptr @ax_at2(ptr %ctx, %AxMat %m, i64 %i0, i64 %j0) nounwind alwaysinline {\nentry:\n"
                 "  %d = extractvalue %AxMat %m, 0\n  %r = extractvalue %AxMat %m, 1\n  %c = extractvalue %AxMat %m, 2\n"
                 "  %in = icmp slt i64 %i0, 0\n  %ia = add i64 %i0, %r\n  %i = select i1 %in, i64 %ia, i64 %i0\n"
                 "  %jn = icmp slt i64 %j0, 0\n  %ja = add i64 %j0, %c\n  %j = select i1 %jn, i64 %ja, i64 %j0\n"
                 "  %bi = icmp uge i64 %i, %r\n  br i1 %bi, label %erri, label %okj\nerri:\n" + R(2, "indeks wiersza poza zakresem (%lld)", "%r") +
                 "  ret ptr null\nokj:\n  %bj = icmp uge i64 %j, %c\n  br i1 %bj, label %errj, label %ok\nerrj:\n" + R(2, "indeks kolumny poza zakresem (%lld)", "%c") +
                 "  ret ptr null\nok:\n  %ic = mul i64 %i, %c\n  %k = add i64 %ic, %j\n  %p = getelementptr double, ptr %d, i64 %k\n  ret ptr %p\n}\n\n";
            h += "define internal ptr @ax_at1(ptr %ctx, %AxMat %m, i64 %i0) nounwind alwaysinline {\nentry:\n"
                 "  %d = extractvalue %AxMat %m, 0\n  %r = extractvalue %AxMat %m, 1\n  %c = extractvalue %AxMat %m, 2\n  %n = mul i64 %r, %c\n"
                 "  %r1 = icmp ne i64 %r, 1\n  %c1 = icmp ne i64 %c, 1\n  %nv = and i1 %r1, %c1\n  br i1 %nv, label %errv, label %okv\nerrv:\n" +
                 R(5, "w kodzie @jit pojedynczy indeks działa tylko dla wektorów (użyj A[i, j])") +
                 "  ret ptr null\nokv:\n  %in = icmp slt i64 %i0, 0\n  %ia = add i64 %i0, %n\n  %i = select i1 %in, i64 %ia, i64 %i0\n"
                 "  %b = icmp uge i64 %i, %n\n  br i1 %b, label %erri, label %ok\nerri:\n" + R(2, "indeks elementu poza zakresem (%lld)", "%n") +
                 "  ret ptr null\nok:\n  %p = getelementptr double, ptr %d, i64 %i\n  ret ptr %p\n}\n\n";
            h += "define internal ptr @ax_el(ptr %ctx, %AxArr %a, i64 %i0) nounwind alwaysinline {\nentry:\n"
                 "  %d = extractvalue %AxArr %a, 0\n  %n = extractvalue %AxArr %a, 1\n  %in = icmp slt i64 %i0, 0\n  %ia = add i64 %i0, %n\n"
                 "  %i = select i1 %in, i64 %ia, i64 %i0\n  %b = icmp uge i64 %i, %n\n  br i1 %b, label %err, label %ok\nerr:\n" + R(2, "indeks listy poza zakresem") +
                 "  ret ptr null\nok:\n  %p = getelementptr i64, ptr %d, i64 %i\n  ret ptr %p\n}\n\n";
        } else {
            h += "define internal ptr @ax_at2(ptr %ctx, %AxMat %m, i64 %i0, i64 %j0) nounwind alwaysinline {\nentry:\n"
                 "  %d = extractvalue %AxMat %m, 0\n  %r = extractvalue %AxMat %m, 1\n  %c = extractvalue %AxMat %m, 2\n"
                 "  %in = icmp slt i64 %i0, 0\n  %ia = add i64 %i0, %r\n  %i = select i1 %in, i64 %ia, i64 %i0\n"
                 "  %jn = icmp slt i64 %j0, 0\n  %ja = add i64 %j0, %c\n  %j = select i1 %jn, i64 %ja, i64 %j0\n"
                 "  %ic = mul i64 %i, %c\n  %k = add i64 %ic, %j\n  %p = getelementptr double, ptr %d, i64 %k\n  ret ptr %p\n}\n\n";
            h += "define internal ptr @ax_at1(ptr %ctx, %AxMat %m, i64 %i0) nounwind alwaysinline {\nentry:\n"
                 "  %d = extractvalue %AxMat %m, 0\n  %r = extractvalue %AxMat %m, 1\n  %c = extractvalue %AxMat %m, 2\n  %n = mul i64 %r, %c\n"
                 "  %in = icmp slt i64 %i0, 0\n  %ia = add i64 %i0, %n\n  %i = select i1 %in, i64 %ia, i64 %i0\n  %p = getelementptr double, ptr %d, i64 %i\n  ret ptr %p\n}\n\n";
            h += "define internal ptr @ax_el(ptr %ctx, %AxArr %a, i64 %i0) nounwind alwaysinline {\nentry:\n"
                 "  %d = extractvalue %AxArr %a, 0\n  %n = extractvalue %AxArr %a, 1\n  %in = icmp slt i64 %i0, 0\n  %ia = add i64 %i0, %n\n"
                 "  %i = select i1 %in, i64 %ia, i64 %i0\n  %p = getelementptr i64, ptr %d, i64 %i\n  ret ptr %p\n}\n\n";
        }
        helpers = h;
    }

    // wczytanie argumentu z tablicy AxVal (32 bajty na element)
    std::string loadArg(const std::string& base, size_t i, JT t) {
        std::string p = val("getelementptr i8, ptr " + base + ", i64 " + std::to_string(32 * i));
        if (t == JT::Bool) return val("icmp ne i64 " + val("load i64, ptr " + p) + ", 0");
        return val("load " + std::string(llty(t)) + ", ptr " + p);
    }

    // cały moduł: funkcje jednostki + punkty wejścia axj_entry / axj_map
    std::string module(Fn* root, const std::vector<bool>& mapped, const std::string& title) {
        emitHelpers(tu.check);
        for (auto& f : tu.fns) function(*f);
        std::string exp = win ? "dllexport " : "";
        bool anyMapped = false;
        for (bool m : mapped) anyMapped = anyMapped || m;
        // axj_entry
        LLFn st;
        F = &st;
        std::vector<std::string> args;
        for (size_t i = 0; i < root->pt.size(); i++) args.push_back(std::string(llty(root->pt[i])) + " " + loadArg("%a", i, root->pt[i]));
        std::string c = "call " + std::string(llty(root->ret)) + " @" + root->cname + "(ptr %ctx, ptr %G";
        for (auto& a : args) c += ", " + a;
        c += ")";
        std::string res;
        if (root->ret == JT::Void) ins(c); else res = val(c);
        std::string e = val("load i32, ptr %ctx, align 4");
        std::string ok = Lbl("ok"), bad = Lbl("bad");
        condbr(val("icmp ne i32 " + e + ", 0"), bad, ok);
        label(bad);
        ins("ret i32 " + e);
        F->term = true;
        label(ok);
        switch (root->ret) {
            case JT::Void: break;
            case JT::Bool: ins("store i64 " + val("zext i1 " + res + " to i64") + ", ptr %r"); break;
            default: ins("store " + std::string(llty(root->ret)) + " " + res + ", ptr %r"); break;
        }
        ins("ret i32 0");
        std::string entry = "define " + exp + "i32 @axj_entry_" + suffix + "(ptr %ctx, ptr %G, ptr %a, ptr %r) nounwind {\nentry:\n" + st.allocas + st.code + "}\n\n";
        std::string mapText;
        if (anyMapped) {
            if (root->ret != JT::F64 && root->ret != JT::I64 && root->ret != JT::Bool) throw NotCompilable{"funkcja elementowa musi zwracać liczbę", 0};
            // fragment: elementy [k0, k1) macierzy wyniku
            LLFn ch;
            ch.isBody = true;
            ch.ctx = "%cctx";
            ch.G = "%cG";
            F = &ch;
            ins("%cctx = load ptr, ptr %env");
            { std::string q = val("getelementptr ptr, ptr %env, i64 1"); ins("%cG = load ptr, ptr " + q); }
            std::string pa = val("load ptr, ptr " + val("getelementptr ptr, ptr %env, i64 2"));
            std::string pr = val("load ptr, ptr " + val("getelementptr ptr, ptr %env, i64 3"));
            std::vector<std::string> fixed(root->pt.size());
            for (size_t i = 0; i < root->pt.size(); i++) if (!mapped[i]) fixed[i] = loadArg(pa, i, root->pt[i]);
            std::string out = val("extractvalue %AxMat " + val("load %AxMat, ptr " + pr) + ", 0");
            countedLoop("%k0", "%k1", [&](const std::string& k) {
                std::string cc = "call " + std::string(llty(root->ret)) + " @" + root->cname + "(ptr %cctx, ptr %cG";
                for (size_t i = 0; i < root->pt.size(); i++) {
                    std::string v = fixed[i];
                    if (mapped[i]) {
                        std::string m = val("load %AxMat, ptr " + val("getelementptr i8, ptr " + pa + ", i64 " + std::to_string(32 * i)));
                        std::string d = val("extractvalue %AxMat " + m + ", 0");
                        std::string el = val("load double, ptr " + val("getelementptr double, ptr " + d + ", i64 " + k));
                        if (root->pt[i] == JT::F64) v = el;
                        else if (root->pt[i] == JT::Bool) v = val("fcmp une double " + el + ", 0.0");
                        else v = val("fptosi double " + el + " to i64");
                    }
                    cc += ", " + std::string(llty(root->pt[i])) + " " + v;
                }
                cc += ")";
                std::string rv = val(cc);
                checkErr();
                std::string dv = root->ret == JT::F64 ? rv : root->ret == JT::Bool ? val("uitofp i1 " + rv + " to double") : val("sitofp i64 " + rv + " to double");
                ins("store double " + dv + ", ptr " + val("getelementptr double, ptr " + out + ", i64 " + k));
            }, false);
            ins("ret void");
            F->term = true;
            mapText = "define internal void @axj_map_chunk(ptr %env, i64 %k0, i64 %k1, i32 %chunk) nounwind {\nentry:\n" + ch.allocas + ch.code + "unwind:\n  ret void\n}\n\n";
            LLFn mp;
            F = &mp;
            std::string env = alloca("[4 x ptr]");
            const char* parts[4] = {"%ctx", "%G", "%a", "%r"};
            for (int i = 0; i < 4; i++) ins(std::string("store ptr ") + parts[i] + ", ptr " + val("getelementptr ptr, ptr " + env + ", i64 " + std::to_string(i)));
            std::string m = val("load %AxMat, ptr %r");
            std::string n = val("mul i64 " + val("extractvalue %AxMat " + m + ", 1") + ", " + val("extractvalue %AxMat " + m + ", 2"));
            std::string small = Lbl("small"), big = Lbl("big"), done = Lbl("done");
            condbr(val("icmp slt i64 " + n + ", 2048"), small, big);
            label(small);
            ins("call void @axj_map_chunk(ptr " + env + ", i64 0, i64 " + n + ", i32 0)");
            br(done);
            label(big);
            std::string Tn = val("call i32 " + ctxField(5) + "(ptr %ctx, i64 " + n + ")");
            ins("call void " + ctxField(6) + "(ptr %ctx, i64 " + n + ", i32 " + Tn + ", ptr @axj_map_chunk, ptr " + env + ")");
            br(done);
            label(done);
            ins("ret i32 " + val("load i32, ptr %ctx, align 4"));
            mapText += "define " + exp + "i32 @axj_map_" + suffix + "(ptr %ctx, ptr %G, ptr %a, ptr %r) nounwind {\nentry:\n" + mp.allocas + mp.code + "}\n\n";
        }
        F = nullptr;
        std::string m = "; Axiom @jit (LLVM IR): " + title + "\n"
                        "%AxMat = type { ptr, i64, i64, ptr }\n%AxArr = type { ptr, i64 }\n"
                        "%AxCtx = type { i32, [256 x i8], ptr, ptr, ptr, ptr, ptr, ptr, ptr }\n\n"
                        "declare double @llvm.sqrt.f64(double)\ndeclare double @llvm.fabs.f64(double)\ndeclare double @llvm.maxnum.f64(double, double)\n\n";
        return m + consts + "\n" + helpers + funcs + entry + mapText;
    }
};

// Fuzja zapytań w kodzie natywnym: łańcuch where / select / take / skip zakończony agregatem
// (sum, count, min, max, average, any, all, first) na liście liczb, macierzy albo zakresie.
// Lambdy są wstawiane w ciało jednej pętli — bez list pośrednich, iteratorów i obiektów funkcji.
// Ta sama postać i semantyka co Gen::fuse (backend C++); .par() jest tu wykonywane sekwencyjnie.
bool LLGen::fusedQuery(Node* e, LV& out) {
    Node* cal = e->a;
    if (cal->k != NK::Attr || cal->flag) return false;
    std::string agg = nameOf(cal->name);
    if (!Gen::queryAgg(agg)) return false;
    std::vector<Node*> stages;
    Node* x = cal->a;
    while (x->k == NK::Call && x->a->k == NK::Attr && !x->a->flag && Gen::queryStage(nameOf(x->a->name))) { stages.push_back(x); x = x->a->a; }
    std::reverse(stages.begin(), stages.end());
    Node* src = x;
    if (src->k == NK::Name && !lookup(src->name)) {
        EnvRef w;
        Value v;
        if (findOuter(src->name, w, v) && isKind(v, Kind::Module)) return false;
    }
    for (Node* a : e->list) if (a->k != NK::ArgPos) nope(e, "argumenty nazwane w zapytaniu @jit");
    auto applyLambda = [&](Node* lam, const LV& arg) {
        if (lam->k != NK::Lambda || !lam->fn || !lam->fn->exprBody || lam->fn->params.size() != 1 ||
            lam->fn->params[0].kind != ParamKind::Normal || lam->fn->params[0].deflt)
            nope(e, "w zapytaniu @jit argumentem musi być lambda jednoargumentowa z wyrażeniem (x => ...)");
        scopes.emplace_back();
        LVar* v = declare(lam, lam->fn->params[0].name);
        storeVar(v, conv(arg, v->t, e));
        LV r = expr(lam->fn->body);
        scopes.pop_back();
        return r;
    };
    // źródło
    bool isRange = src->k == NK::Range || (src->k == NK::Call && src->a->k == NK::Name && nameOf(src->a->name) == "range" && !lookup(src->a->name));
    LRange r;
    LV mat;
    if (isRange) r = rangeOf(src, e);
    else {
        LV s = expr(src);
        if (s.t == JT::ArrF || s.t == JT::ArrI) {
            r.kind = 2; r.arr = s; r.elem = s.t == JT::ArrF ? JT::F64 : JT::I64;
            r.n = LV{val("extractvalue %AxArr " + s.v + ", 1"), JT::I64};
        } else if (s.t == JT::Mat) {
            if (!stages.empty() || (agg != "sum" && agg != "min" && agg != "max") || !e->list.empty()) nope(e, "zapytanie na macierzy (w @jit: A.sum(), A.min(), A.max())");
            mat = s;
            r.kind = 3; r.elem = JT::F64;
            r.n = LV{val("mul i64 " + val("extractvalue %AxMat " + s.v + ", 1") + ", " + val("extractvalue %AxMat " + s.v + ", 2")), JT::I64};
        } else return false;
    }
    bool par = false, positional = false;
    for (Node* st : stages) {
        std::string m = nameOf(st->a->name);
        if (m == "par") { if (!st->list.empty()) nope(e, ".par(...) z opcjami w @jit"); par = true; }
        else if (m == "seq") par = false;
        else if (m == "take" || m == "skip") positional = true;
    }
    if (par && positional) nope(e, "take / skip w zapytaniu równoległym (wykona interpreter)");
    if (e->list.size() > 1) nope(e, agg + "() w @jit przyjmuje najwyżej jedną lambdę");
    if (agg == "all" && e->list.empty()) nope(e, "all() wymaga predykatu");
    // liczniki take / skip (przed pętlą)
    std::vector<std::pair<std::string, std::string>> counters;   // (limit, licznik)
    for (Node* st : stages) {
        std::string m = nameOf(st->a->name);
        if (m != "take" && m != "skip") continue;
        if (st->list.size() != 1 || st->list[0]->k != NK::ArgPos) nope(e, m + "() wymaga jednego argumentu");
        std::string lim = conv(expr(st->list[0]->a), JT::I64, e).v;
        std::string cnt = alloca("i64");
        ins("store i64 0, ptr " + cnt);
        counters.emplace_back(lim, cnt);
    }
    // stan agregatu: typ wyniku ustalany przez suchą analizę łańcucha (typ wartości po etapach)
    std::string s0, s1;   // sloty stanu
    JT vt = JT::None, rt = JT::None;
    {
        // przed pętlą: typ wartości końcowej z suchej analizy całego łańcucha
        JT t = chainType(e, src, stages, r, mat);
        vt = t == JT::Bool ? JT::I64 : t;
        std::string VT = llty(vt);
        if (agg == "sum") { s0 = alloca(VT); ins("store " + VT + " " + llZero(vt) + ", ptr " + s0); rt = vt; }
        else if (agg == "count") { s0 = alloca("i64"); ins("store i64 0, ptr " + s0); rt = JT::I64; }
        else if (agg == "average") { s0 = alloca("double"); s1 = alloca("i64"); ins("store double 0.0, ptr " + s0); ins("store i64 0, ptr " + s1); rt = JT::F64; }
        else if (agg == "min" || agg == "max" || agg == "first") {
            s0 = alloca(VT); s1 = alloca("i1");
            ins("store " + VT + " " + llZero(vt) + ", ptr " + s0);
            ins("store i1 false, ptr " + s1);
            rt = vt;
        } else { s0 = alloca("i1"); ins(std::string("store i1 ") + (agg == "all" ? "true" : "false") + ", ptr " + s0); rt = JT::Bool; }
    }
    countedLoop("0", r.n.v, [&](const std::string& kv) {
        std::string brk = F->loops.back().second, cont = F->loops.back().first;
        LV cur;
        if (r.kind == 3) {
            std::string d = val("extractvalue %AxMat " + mat.v + ", 0");
            cur = LV{val("load double, ptr " + val("getelementptr double, ptr " + d + ", i64 " + kv)), JT::F64};
        } else cur = loopValue(r, kv);
        size_t ci = 0;
        for (Node* st : stages) {
            std::string m = nameOf(st->a->name);
            if (m == "par" || m == "seq") continue;
            if (st->list.size() != 1 || st->list[0]->k != NK::ArgPos) nope(e, m + "() wymaga jednego argumentu");
            if (m == "take" || m == "skip") {
                auto& c = counters[ci++];
                std::string cv = val("load i64, ptr " + c.second);
                std::string inc = val("add i64 " + cv + ", 1");
                std::string go = Lbl("q");
                if (m == "take") {
                    condbr(val("icmp sge i64 " + cv + ", " + c.first), brk, go);
                    label(go);
                    ins("store i64 " + inc + ", ptr " + c.second);
                } else {
                    std::string sk = Lbl("qs");
                    condbr(val("icmp slt i64 " + cv + ", " + c.first), sk, go);
                    label(sk);
                    ins("store i64 " + inc + ", ptr " + c.second);
                    br(cont);
                    label(go);
                }
                continue;
            }
            LV res = applyLambda(st->list[0]->a, cur);
            if (m == "where") {
                std::string go = Lbl("q");
                condbr(truthy(res, e), go, cont);
                label(go);
            } else {
                if (!isNum(res.t)) nope(e, "select() w @jit musi dawać liczbę");
                cur = res;
            }
        }
        LV v = cur;
        if (!e->list.empty()) {
            LV res = applyLambda(e->list[0]->a, cur);
            if (agg == "sum" || agg == "min" || agg == "max" || agg == "average") {
                if (!isNum(res.t)) nope(e, agg + "() w @jit: selektor musi dawać liczbę");
                v = res;
            } else if (agg == "all") {
                std::string go = Lbl("q"), no = Lbl("qn");
                condbr(truthy(res, e), go, no);
                label(no);
                ins("store i1 false, ptr " + s0);
                br(brk);
                label(go);
                return;
            } else {
                std::string go = Lbl("q");
                condbr(truthy(res, e), go, cont);
                label(go);
            }
        }
        if (!isNum(v.t)) nope(e, "zapytanie @jit na elementach nieliczbowych");
        vt = v.t == JT::Bool ? JT::I64 : v.t;
        std::string V = conv(v, vt, e).v, VT = llty(vt);
        if (agg == "sum") ins("store " + VT + " " + val(std::string(vt == JT::F64 ? "fadd " : "add ") + VT + " " + val("load " + VT + ", ptr " + s0) + ", " + V) + ", ptr " + s0);
        else if (agg == "count") ins("store i64 " + val("add i64 " + val("load i64, ptr " + s0) + ", 1") + ", ptr " + s0);
        else if (agg == "average") {
            ins("store double " + val("fadd double " + val("load double, ptr " + s0) + ", " + conv(LV{V, vt}, JT::F64, e).v) + ", ptr " + s0);
            ins("store i64 " + val("add i64 " + val("load i64, ptr " + s1) + ", 1") + ", ptr " + s1);
        } else if (agg == "min" || agg == "max") {
            std::string b = val("load " + VT + ", ptr " + s0), h = val("load i1, ptr " + s1);
            std::string cmp = vt == JT::F64 ? val(std::string("fcmp ") + (agg == "min" ? "olt" : "ogt") + " double " + V + ", " + b)
                                            : val(std::string("icmp ") + (agg == "min" ? "slt" : "sgt") + " i64 " + V + ", " + b);
            std::string take = val("or i1 " + val("xor i1 " + h + ", true") + ", " + cmp);
            ins("store " + VT + " " + val("select i1 " + take + ", " + VT + " " + V + ", " + VT + " " + b) + ", ptr " + s0);
            ins("store i1 true, ptr " + s1);
        } else if (agg == "any") {
            ins("store i1 true, ptr " + s0);
            br(brk);
        } else {   // first
            ins("store " + VT + " " + V + ", ptr " + s0);
            ins("store i1 true, ptr " + s1);
            br(brk);
        }
    });
    if (agg == "average") {
        std::string c = val("load i64, ptr " + s1);
        guard(val("icmp eq i64 " + c + ", 0"), 3, "average() pustej sekwencji");
        out = LV{val("fdiv double " + val("load double, ptr " + s0) + ", " + val("sitofp i64 " + c + " to double")), JT::F64};
    } else if (agg == "min" || agg == "max" || agg == "first") {
        guard(val("xor i1 " + val("load i1, ptr " + s1) + ", true"), agg == "first" ? 8 : 3, agg == "first" ? "first(): brak pasującego elementu" : agg + "() pustej sekwencji");
        out = LV{val("load " + std::string(llty(rt)) + ", ptr " + s0), rt};
    } else out = LV{val("load " + std::string(llty(rt)) + ", ptr " + s0), rt};
    return true;
}

// typ wartości docierającej do agregatu (sucha analiza: kod jest odrzucany)
JT LLGen::chainType(Node* e, Node* src, const std::vector<Node*>& stages, const LRange& r, const LV& mat) {
    LLFn saved = *F;
    auto savedScopes = scopes;
    auto savedStrs = strs;
    std::string savedConsts = consts;
    JT t = r.elem;
    LV cur{r.kind == 3 ? "0.0" : r.kind == 1 || r.elem == JT::F64 ? "0.0" : "0", r.elem};
    (void)src;
    (void)mat;
    auto apply = [&](Node* lam) {
        scopes.emplace_back();
        LVar* v = declare(lam, lam->fn->params[0].name);
        storeVar(v, conv(cur, v->t, e));
        LV res = expr(lam->fn->body);
        scopes.pop_back();
        return res;
    };
    for (Node* st : stages) {
        std::string m = nameOf(st->a->name);
        if (m != "select") continue;
        Node* lam = st->list[0]->a;
        if (lam->k != NK::Lambda || !lam->fn || !lam->fn->exprBody || lam->fn->params.size() != 1) nope(e, "lambda w zapytaniu @jit");
        cur = apply(lam);
        t = cur.t;
    }
    std::string agg = nameOf(e->a->name);
    if (!e->list.empty() && (agg == "sum" || agg == "min" || agg == "max" || agg == "average")) {
        Node* lam = e->list[0]->a;
        if (lam->k != NK::Lambda || !lam->fn || !lam->fn->exprBody || lam->fn->params.size() != 1) nope(e, "lambda w zapytaniu @jit");
        t = apply(lam).t;
    }
    *F = saved;
    scopes = savedScopes;
    strs = savedStrs;
    consts = savedConsts;
    return t;
}

// ======================================================================= wykonanie LLVM IR
// 1) LLVM ORC (LLJIT) w procesie: biblioteka LLVM-C ładowana dynamicznie — bez zależności przy budowaniu.
//    Szukana w AXIOM_LLVM (plik albo katalog), w PATH i w typowych miejscach instalacji LLVM.
// 2) clang: plik .ll kompilowany do biblioteki dynamicznej w .axcache (AXIOM_CLANG albo clang z PATH).
using LLVMRef = void*;
struct LlvmApi {
    bool tried = false, ok = false;
    std::string why, lib;
    LLVMRef (*ContextCreate)() = nullptr;
    LLVMRef (*CreateMemoryBufferWithMemoryRangeCopy)(const char*, size_t, const char*) = nullptr;
    int (*ParseIRInContext)(LLVMRef, LLVMRef, LLVMRef*, char**) = nullptr;
    void (*DisposeMessage)(char*) = nullptr;
    char* (*GetDefaultTargetTriple)() = nullptr;
    char* (*GetHostCPUName)() = nullptr;
    char* (*GetHostCPUFeatures)() = nullptr;
    int (*GetTargetFromTriple)(const char*, LLVMRef*, char**) = nullptr;
    LLVMRef (*CreateTargetMachine)(LLVMRef, const char*, const char*, const char*, int, int, int) = nullptr;
    LLVMRef (*CreateTargetDataLayout)(LLVMRef) = nullptr;
    void (*SetModuleDataLayout)(LLVMRef, LLVMRef) = nullptr;
    void (*SetTarget)(LLVMRef, const char*) = nullptr;
    LLVMRef (*CreatePassBuilderOptions)() = nullptr;
    LLVMRef (*RunPasses)(LLVMRef, const char*, LLVMRef, LLVMRef) = nullptr;
    void (*DisposePassBuilderOptions)(LLVMRef) = nullptr;
    char* (*GetErrorMessage)(LLVMRef) = nullptr;
    void (*DisposeErrorMessage)(char*) = nullptr;
    LLVMRef (*OrcCreateLLJIT)(LLVMRef*, LLVMRef) = nullptr;
    LLVMRef (*OrcLLJITGetMainJITDylib)(LLVMRef) = nullptr;
    char (*OrcLLJITGetGlobalPrefix)(LLVMRef) = nullptr;
    LLVMRef (*OrcCreateDynamicLibrarySearchGeneratorForProcess)(LLVMRef*, char, void*, void*) = nullptr;
    void (*OrcJITDylibAddGenerator)(LLVMRef, LLVMRef) = nullptr;
    LLVMRef (*OrcCreateNewThreadSafeContext)() = nullptr;
    LLVMRef (*OrcCreateNewThreadSafeContextFromLLVMContext)(LLVMRef) = nullptr;   // LLVM >= 21
    LLVMRef (*OrcThreadSafeContextGetContext)(LLVMRef) = nullptr;                  // LLVM <= 20
    void (*OrcDisposeThreadSafeContext)(LLVMRef) = nullptr;
    LLVMRef (*OrcCreateNewThreadSafeModule)(LLVMRef, LLVMRef) = nullptr;
    LLVMRef (*OrcLLJITAddLLVMIRModule)(LLVMRef, LLVMRef, LLVMRef) = nullptr;
    LLVMRef (*OrcLLJITLookup)(LLVMRef, uint64_t*, const char*) = nullptr;
    LLVMRef jit = nullptr, tm = nullptr;
    std::string triple;
    std::set<std::string> loaded;   // przyrostki modułów już dodanych do JIT
};

std::vector<std::string> llvmCandidates() {
    std::vector<std::string> c;
    if (const char* e = std::getenv("AXIOM_LLVM")) {
        std::string p = e;
        std::error_code ec;
        if (fs::is_directory(fs::u8path(p), ec)) {
#ifdef _WIN32
            c.push_back(toUtf8(fs::u8path(p) / "LLVM-C.dll"));
            c.push_back(toUtf8(fs::u8path(p) / "bin" / "LLVM-C.dll"));
#else
            for (const char* n : {"libLLVM.so", "libLLVM.dylib", "lib/libLLVM.so", "lib/libLLVM.dylib"}) c.push_back(toUtf8(fs::u8path(p) / n));
#endif
        } else c.push_back(p);
    }
#ifdef _WIN32
    c.push_back("LLVM-C.dll");
    for (const char* base : {"ProgramFiles", "ProgramW6432"})
        if (const char* pf = std::getenv(base)) c.push_back(std::string(pf) + "\\LLVM\\bin\\LLVM-C.dll");
#elif defined(__APPLE__)
    c.push_back("libLLVM.dylib");
    for (const char* pre : {"/opt/homebrew/opt/llvm", "/usr/local/opt/llvm"}) c.push_back(std::string(pre) + "/lib/libLLVM.dylib");
    for (int v = 22; v >= 15; v--)
        for (const char* pre : {"/opt/homebrew/opt/llvm@", "/usr/local/opt/llvm@"}) c.push_back(std::string(pre) + std::to_string(v) + "/lib/libLLVM.dylib");
#else
    c.push_back("libLLVM.so");
    for (int v = 22; v >= 15; v--) {
        std::string s = std::to_string(v);
        c.push_back("libLLVM-" + s + ".so.1");
        c.push_back("libLLVM.so." + s + ".1");
        c.push_back("libLLVM-" + s + ".so");
        c.push_back("/usr/lib/llvm-" + s + "/lib/libLLVM.so");
        c.push_back("/usr/lib/llvm-" + s + "/lib/libLLVM-" + s + ".so");
    }
#endif
    return c;
}

std::string llvmErr(LlvmApi& A, LLVMRef err) {
    if (!err) return "";
    char* m = A.GetErrorMessage(err);
    std::string s = m ? m : "błąd LLVM";
    if (m) A.DisposeErrorMessage(m);
    return s;
}

LlvmApi& llvmApi() {
    static LlvmApi A;
    if (A.tried) return A;
    A.tried = true;
    if (const char* off = std::getenv("AXIOM_LLVM")) if (std::string(off) == "0") { A.why = "LLVM wyłączone (AXIOM_LLVM=0)"; return A; }
    void* h = nullptr;
    for (auto& c : llvmCandidates()) { h = loadNativeLibrary(c); if (h) { A.lib = c; break; } }
    if (!h) { A.why = "nie znaleziono biblioteki LLVM-C (zainstaluj LLVM albo ustaw AXIOM_LLVM)"; return A; }
    bool missing = false;
    std::string miss;
    auto get = [&](auto& fp, const char* name, bool required = true) {
        fp = reinterpret_cast<std::remove_reference_t<decltype(fp)>>(nativeSymbol(h, name));
        if (!fp && required) { missing = true; if (miss.empty()) miss = name; }
    };
    get(A.ContextCreate, "LLVMContextCreate");
    get(A.CreateMemoryBufferWithMemoryRangeCopy, "LLVMCreateMemoryBufferWithMemoryRangeCopy");
    get(A.ParseIRInContext, "LLVMParseIRInContext");
    get(A.DisposeMessage, "LLVMDisposeMessage");
    get(A.GetDefaultTargetTriple, "LLVMGetDefaultTargetTriple");
    get(A.GetHostCPUName, "LLVMGetHostCPUName");
    get(A.GetHostCPUFeatures, "LLVMGetHostCPUFeatures");
    get(A.GetTargetFromTriple, "LLVMGetTargetFromTriple");
    get(A.CreateTargetMachine, "LLVMCreateTargetMachine");
    get(A.CreateTargetDataLayout, "LLVMCreateTargetDataLayout");
    get(A.SetModuleDataLayout, "LLVMSetModuleDataLayout");
    get(A.SetTarget, "LLVMSetTarget");
    get(A.CreatePassBuilderOptions, "LLVMCreatePassBuilderOptions", false);
    get(A.RunPasses, "LLVMRunPasses", false);
    get(A.DisposePassBuilderOptions, "LLVMDisposePassBuilderOptions", false);
    get(A.GetErrorMessage, "LLVMGetErrorMessage");
    get(A.DisposeErrorMessage, "LLVMDisposeErrorMessage");
    get(A.OrcCreateLLJIT, "LLVMOrcCreateLLJIT");
    get(A.OrcLLJITGetMainJITDylib, "LLVMOrcLLJITGetMainJITDylib");
    get(A.OrcLLJITGetGlobalPrefix, "LLVMOrcLLJITGetGlobalPrefix");
    get(A.OrcCreateDynamicLibrarySearchGeneratorForProcess, "LLVMOrcCreateDynamicLibrarySearchGeneratorForProcess", false);
    get(A.OrcJITDylibAddGenerator, "LLVMOrcJITDylibAddGenerator", false);
    get(A.OrcCreateNewThreadSafeContext, "LLVMOrcCreateNewThreadSafeContext", false);
    get(A.OrcCreateNewThreadSafeContextFromLLVMContext, "LLVMOrcCreateNewThreadSafeContextFromLLVMContext", false);
    get(A.OrcThreadSafeContextGetContext, "LLVMOrcThreadSafeContextGetContext", false);
    get(A.OrcDisposeThreadSafeContext, "LLVMOrcDisposeThreadSafeContext");
    get(A.OrcCreateNewThreadSafeModule, "LLVMOrcCreateNewThreadSafeModule");
    get(A.OrcLLJITAddLLVMIRModule, "LLVMOrcLLJITAddLLVMIRModule");
    get(A.OrcLLJITLookup, "LLVMOrcLLJITLookup");
    if (!A.OrcCreateNewThreadSafeContextFromLLVMContext && !(A.OrcCreateNewThreadSafeContext && A.OrcThreadSafeContextGetContext)) { missing = true; miss = "LLVMOrcCreateNewThreadSafeContext"; }
    if (missing) { A.why = A.lib + ": brak funkcji " + miss + " (wymagane LLVM >= 15)"; return A; }
    // inicjalizacja celu sprzętowego (funkcje eksportowane przez LLVM-C)
#if defined(__aarch64__) || defined(_M_ARM64)
    const char* arch = "AArch64";
#else
    const char* arch = "X86";
#endif
    for (const char* part : {"TargetInfo", "Target", "TargetMC", "AsmPrinter"}) {
        void (*init)() = nullptr;
        init = reinterpret_cast<void (*)()>(nativeSymbol(h, std::string("LLVMInitialize") + arch + part));
        if (!init) { A.why = A.lib + ": brak LLVMInitialize" + arch + part; return A; }
        init();
    }
    char* tr = A.GetDefaultTargetTriple();
    A.triple = tr ? tr : "";
    if (tr) A.DisposeMessage(tr);
    LLVMRef target = nullptr;
    char* err = nullptr;
    if (A.GetTargetFromTriple(A.triple.c_str(), &target, &err)) {
        A.why = std::string("LLVM: ") + (err ? err : "nieznany cel");
        if (err) A.DisposeMessage(err);
        return A;
    }
    char* cpu = A.GetHostCPUName();
    char* feat = A.GetHostCPUFeatures();
    A.tm = A.CreateTargetMachine(target, A.triple.c_str(), cpu ? cpu : "", feat ? feat : "", 3 /*Aggressive*/, 0 /*RelocDefault*/, 1 /*JITDefault*/);
    if (cpu) A.DisposeMessage(cpu);
    if (feat) A.DisposeMessage(feat);
    if (std::string e = llvmErr(A, A.OrcCreateLLJIT(&A.jit, nullptr)); !e.empty() || !A.jit) { A.why = "LLVM ORC: " + e; return A; }
    if (A.OrcCreateDynamicLibrarySearchGeneratorForProcess && A.OrcJITDylibAddGenerator) {
        LLVMRef gen = nullptr;
        if (!A.OrcCreateDynamicLibrarySearchGeneratorForProcess(&gen, A.OrcLLJITGetGlobalPrefix(A.jit), nullptr, nullptr) && gen)
            A.OrcJITDylibAddGenerator(A.OrcLLJITGetMainJITDylib(A.jit), gen);
    }
    A.ok = true;
    return A;
}

// Kompiluje moduł w procesie i zwraca adresy podanych funkcji.
bool llvmOrcCompile(const std::string& ir, const std::string& suffix, const std::vector<std::string>& names, std::vector<void*>& out, std::string& err) {
    LlvmApi& A = llvmApi();
    if (!A.ok) { err = A.why; return false; }
    if (!A.loaded.count(suffix)) {
        LLVMRef ctx = nullptr, tsc = nullptr;
        if (A.OrcCreateNewThreadSafeContextFromLLVMContext) { ctx = A.ContextCreate(); tsc = A.OrcCreateNewThreadSafeContextFromLLVMContext(ctx); }
        else { tsc = A.OrcCreateNewThreadSafeContext(); ctx = A.OrcThreadSafeContextGetContext(tsc); }
        LLVMRef buf = A.CreateMemoryBufferWithMemoryRangeCopy(ir.data(), ir.size(), "axiom");
        LLVMRef mod = nullptr;
        char* msg = nullptr;
        if (A.ParseIRInContext(ctx, buf, &mod, &msg)) {
            err = std::string("LLVM IR: ") + (msg ? msg : "błąd analizy");
            if (msg) A.DisposeMessage(msg);
            A.OrcDisposeThreadSafeContext(tsc);
            return false;
        }
        A.SetTarget(mod, A.triple.c_str());
        if (A.tm) {
            LLVMRef dl = A.CreateTargetDataLayout(A.tm);
            A.SetModuleDataLayout(mod, dl);
        }
        if (A.RunPasses && A.CreatePassBuilderOptions) {
            LLVMRef opts = A.CreatePassBuilderOptions();
            std::string e = llvmErr(A, A.RunPasses(mod, "default<O2>", A.tm, opts));
            A.DisposePassBuilderOptions(opts);
            if (!e.empty()) { err = "LLVM (optymalizacja): " + e; A.OrcDisposeThreadSafeContext(tsc); return false; }
        }
        LLVMRef tsm = A.OrcCreateNewThreadSafeModule(mod, tsc);
        A.OrcDisposeThreadSafeContext(tsc);
        if (std::string e = llvmErr(A, A.OrcLLJITAddLLVMIRModule(A.jit, A.OrcLLJITGetMainJITDylib(A.jit), tsm)); !e.empty()) { err = "LLVM ORC: " + e; return false; }
        A.loaded.insert(suffix);
    }
    out.clear();
    for (auto& n : names) {
        uint64_t addr = 0;
        if (std::string e = llvmErr(A, A.OrcLLJITLookup(A.jit, &addr, n.c_str())); !e.empty() || !addr) { err = "LLVM ORC: " + (e.empty() ? "brak symbolu " + n : e); return false; }
        out.push_back(reinterpret_cast<void*>(addr));
    }
    return true;
}

std::string clangPath() {
    static std::string path;
    static bool done = false;
    if (done) return path;
    done = true;
    if (const char* e = std::getenv("AXIOM_CLANG")) { path = e; return path; }
#ifdef _WIN32
    std::string w = runCapture("where clang 2>nul");
    if (!w.empty()) { path = w.substr(0, w.find_first_of("\r\n")); return path; }
    for (const char* base : {"ProgramFiles", "ProgramW6432"})
        if (const char* pf = std::getenv(base)) {
            std::error_code ec;
            fs::path p = fs::u8path(pf) / "LLVM" / "bin" / "clang.exe";
            if (fs::exists(p, ec)) { path = toUtf8(p); return path; }
        }
#else
    for (const char* c : {"clang", "clang-20", "clang-19", "clang-18", "clang-17", "clang-16", "clang-15"}) {
        std::string w = runCapture(std::string("command -v ") + c + " 2>/dev/null");
        if (!w.empty()) { path = w.substr(0, w.find_first_of("\r\n")); return path; }
    }
#endif
    return path;
}

// .ll -> biblioteka dynamiczna przez clang (z pamięcią podręczną jak w backendzie C++)
bool llvmClangCompile(Interp& I, const std::string& ir, std::string& libPath, std::string& err) {
    std::string clang = clangPath();
    if (clang.empty()) { err = "nie znaleziono clang"; return false; }
    std::string dir = jitCacheDir(I);
    fs::path lib = fs::u8path(dir) / ("axllvm_" + hashHex(ir) + nativeLibExt());
    libPath = toUtf8(lib);
    std::error_code ec;
    if (fs::exists(lib, ec)) return true;
    std::string base = toUtf8(fs::u8path(dir) / ("axllvm_tmp_" + hashHex(ir)));
    std::string ll = base + ".ll", log = base + ".log", tmpLib = base + nativeLibExt();
    if (!writeAllFile(ll, ir)) { err = "nie można zapisać pliku w " + dir; return false; }
#ifdef _WIN32
    std::string cmd = "\"" + clang + "\" -O2 -march=native -shared -Wno-override-module -o \"" + tmpLib + "\" \"" + ll + "\"";
#else
    std::string cmd = "'" + clang + "' -O2 -march=native -shared -fPIC -Wno-override-module -o '" + tmpLib + "' '" + ll + "'";
#endif
    int rc = runTool(cmd, log);
    bool ok = rc == 0 && fs::exists(fs::u8path(tmpLib), ec);
    if (!ok) {
        std::string l;
        readAllFile(log, l);
        if (l.size() > 600) l.resize(600);
        err = "błąd clang: " + l;
    } else {
        fs::rename(fs::u8path(tmpLib), lib, ec);
        if (ec) fs::remove(fs::u8path(tmpLib), ec);
    }
    for (const char* ext : {".log", ".exp", ".lib"}) fs::remove(fs::u8path(base + ext), ec);
    if (!std::getenv("AXIOM_JIT_KEEP")) fs::remove(fs::u8path(ll), ec);
    return ok;
}

// Generuje moduł LLVM IR dla jednostki (po analizie typów) i nadaje unikalny przyrostek nazw wejściowych.
std::string llvmModule(TU& tu, Fn* root, const std::vector<bool>& mapped, const std::string& title, std::string& suffix) {
    LLGen g(tu);
    tu.changed = false;
    std::string ir = g.module(root, mapped, title);
    suffix = hashHex(ir).substr(0, 16);
    for (size_t p; (p = ir.find("AXSFX")) != std::string::npos;) ir.replace(p, 5, suffix);
    return ir;
}
