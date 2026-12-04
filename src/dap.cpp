// Axiom — debugger (Debug Adapter Protocol) po stdio: axiom dap
// Punkty przerwania (także warunkowe), krokowanie (step in / over / out), pauza, stos wywołań,
// zmienne lokalne i globalne (z rozwijaniem list, słowników i obiektów), wyrażenia w konsoli debugowania.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "json.h"
#include "interp.h"
#include "parser.h"
#include "tools.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace ax {

DebugHook g_debugHook = nullptr;
RaiseHook g_raiseHook = nullptr;
InputHook g_inputHook = nullptr;
OutputHook g_outputHook = nullptr;

namespace {

namespace fs = std::filesystem;

std::string normPath(const std::string& p) {
    std::error_code ec;
    fs::path fp = fs::u8path(p);
    fs::path abs = fs::weakly_canonical(fp, ec);
    if (ec) abs = fs::absolute(fp, ec);
    auto u = abs.u8string();
    std::string s(u.begin(), u.end());
    for (auto& c : s) {
        if (c == '\\') c = '/';
#ifdef _WIN32
        c = (char)std::tolower((unsigned char)c);
#endif
    }
    return s;
}

enum class Mode { Run, StepIn, StepOver, StepOut, Pause };

struct Breakpoint { int line; std::string condition; int id; };

struct VarRef {
    enum { Scope, Value_ } kind;
    EnvRef env;            // Scope: zmienne od tego zasięgu do granicy funkcji (lub cały moduł)
    bool globals = false;
    Value value;           // Value_: elementy / pola
};

struct StopFrame { std::string name, file; int line; EnvRef env; };

struct Debugger {
    Interp* I = nullptr;
    // kolejka komunikatów z wątku czytającego
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Json> queue;
    std::atomic<bool> hasMessages{false};
    bool inputClosed = false;

    std::map<std::string, std::vector<Breakpoint>> breakpoints;   // znormalizowana ścieżka -> punkty
    int nextBpId = 1;
    Mode mode = Mode::Run;
    size_t stepDepth = 0;
    bool stopOnEntry = false, launched = false, configured = false, terminated = false, disconnected = false;
    std::string program;
    std::vector<std::string> args;
    int seq = 1;
    // miejsce ostatniego zatrzymania (żeby nie zatrzymywać się kilka razy w jednej linii)
    std::string lastFile;
    int lastLine = -1;
    size_t lastDepth = 0;
    Node* lastNode = nullptr;
    std::map<const std::string*, std::string> normCache;

    bool breakRaised = false, breakUncaught = true;   // filtry wyjątków (setExceptionBreakpoints)
    Node* curNode = nullptr;
    EnvRef curEnv;
    Value lastExc;
    std::vector<StopFrame> stack;
    std::vector<VarRef> refs;   // variablesReference = indeks + 1
    EnvRef moduleEnv;

    void send(Json j) {
        j.set("seq", seq++);
        sendMessage(j);
    }
    void event(const std::string& name, Json body = Json::obj()) {
        Json e = Json::obj();
        e.set("type", "event");
        e.set("event", name);
        e.set("body", body);
        send(e);
    }
    void respond(const Json& req, Json body = Json::obj(), bool ok = true, const std::string& msg = "") {
        Json r = Json::obj();
        r.set("type", "response");
        r.set("request_seq", req["seq"].num());
        r.set("success", ok);
        r.set("command", req["command"].str());
        if (!ok) r.set("message", msg);
        r.set("body", body);
        send(r);
    }
    void output(const std::string& text, const char* category) {
        Json b = Json::obj();
        b.set("category", category);
        b.set("output", text);
        event("output", b);
    }

    Json pop(bool block) {
        std::unique_lock<std::mutex> lk(mu);
        if (block) cv.wait(lk, [&] { return !queue.empty() || inputClosed; });
        if (queue.empty()) return Json();
        Json j = std::move(queue.front());
        queue.pop_front();
        hasMessages = !queue.empty();
        return j;
    }

    const std::string& norm(const std::string* f) {
        auto it = normCache.find(f);
        if (it != normCache.end()) return it->second;
        return normCache[f] = normPath(f ? *f : "");
    }

    // ---------------------------------------------------------------- zatrzymanie
    void buildStack(Node* s, const EnvRef& env) {
        stack.clear();
        refs.clear();
        // ramka bieżąca
        std::string curName = I->frames.empty() ? "<moduł>" : I->frames.back().fn->decl->name;
        stack.push_back({curName, I->curFile ? *I->curFile : program, s->line, env});
        for (size_t i = I->frames.size(); i-- > 0;) {
            const Frame& fr = I->frames[i];
            std::string name = i == 0 ? "<moduł>" : I->frames[i - 1].fn->decl->name;
            EnvRef fenv = i == 0 ? moduleEnv : I->frames[i - 1].env;
            stack.push_back({name, fr.callFile ? *fr.callFile : program, fr.callLine, fenv});
        }
    }

    void stop(const char* reason, Node* s, const EnvRef& env) {
        buildStack(s, env);
        lastFile = norm(I->curFile);
        lastLine = s->line;
        lastDepth = I->frames.size();
        lastNode = s;
        Json b = Json::obj();
        b.set("reason", reason);
        if (!lastExc.isNone()) {
            b.set("description", I->typeName(lastExc));
            std::string m;
            try { m = I->str(lastExc); } catch (...) {}
            b.set("text", I->typeName(lastExc) + (m.empty() ? "" : ": " + m));
        }
        b.set("threadId", 1);
        b.set("allThreadsStopped", true);
        event("stopped", b);
        mode = Mode::Run;
        // pętla poleceń w czasie pauzy
        for (;;) {
            Json req = pop(true);
            if (req.isNull()) { disconnected = true; throw ExitRequest{0}; }
            std::string cmd = req["command"].str();
            if (cmd == "continue") { mode = Mode::Run; Json body = Json::obj(); body.set("allThreadsContinued", true); respond(req, body); break; }
            if (cmd == "next") { mode = Mode::StepOver; stepDepth = I->frames.size(); respond(req); break; }
            if (cmd == "stepIn") { mode = Mode::StepIn; respond(req); break; }
            if (cmd == "stepOut") { mode = Mode::StepOut; stepDepth = I->frames.size(); respond(req); break; }
            if (handleCommon(req)) {
                if (disconnected) throw ExitRequest{0};
                continue;
            }
            respond(req, Json::obj(), false, "nieobsługiwane w czasie pauzy: " + cmd);
        }
        stack.clear();
        refs.clear();
    }

    bool conditionTrue(const std::string& cond, const EnvRef& env) {
        if (cond.empty()) return true;
        try {
            Value v = evalText(cond, env);
            return I->truthy(v);
        } catch (...) {
            return true;   // błąd w warunku: zatrzymujemy się, żeby użytkownik to zobaczył
        }
    }

    // input(): monit w konsoli debugowania; odpowiedzią jest najbliższe wyrażenie wpisane w konsoli (evaluate, context "repl")
    bool onInput(const std::string& prompt, std::string& line) {
        output(prompt + (prompt.empty() || prompt.back() == ' ' ? "" : " ") + "\n", "stdout");
        output(L("[input] wpisz odpowiedź w konsoli debugowania (Debug Console) i naciśnij Enter\n",
                 "[input] type the answer in the Debug Console and press Enter\n"), "console");
        for (;;) {
            Json req = pop(true);
            if (req.isNull()) { disconnected = true; throw ExitRequest{0}; }
            std::string cmd = req["command"].str();
            if (cmd == "evaluate" && req["arguments"]["context"].str() == "repl") {
                line = req["arguments"]["expression"].str();
                Json body = Json::obj();
                body.set("result", "");
                body.set("variablesReference", 0);
                respond(req, body);
                output(line + "\n", "stdout");
                return true;
            }
            if (cmd == "pause") { mode = Mode::Pause; respond(req); continue; }
            if (!handleCommon(req)) respond(req, Json::obj(), false, L("program czeka na input()", "the program is waiting for input()"));
            if (disconnected) throw ExitRequest{0};
        }
    }

    void onRaise(const Value& exc, bool uncaught) {
        if (!curNode) return;
        std::string type = I->typeName(exc);
        if (type == "StopIteration" || type == "StopAsyncIteration" || type == "GeneratorExit") return;   // sterowanie pętlą
        if (!(breakRaised || (breakUncaught && uncaught))) return;
        lastExc = exc;
        stop("exception", curNode, curEnv);
        lastExc = Value();
    }

    void onStatement(Node* s, const EnvRef& env) {
        if (!I->frames.empty()) I->frames.back().env = env;
        else moduleEnv = env;
        curNode = s;
        curEnv = env;
        if (hasMessages) {   // polecenia w czasie działania (punkty przerwania, pauza)
            for (;;) {
                Json req = pop(false);
                if (req.isNull()) break;
                if (req["command"].str() == "pause") { mode = Mode::Pause; respond(req); continue; }
                if (!handleCommon(req)) respond(req, Json::obj(), false, "program działa");
                if (disconnected) throw ExitRequest{0};
            }
        }
        if (s->k == NK::Block && !s->flag) return;   // grupy instrukcji bez własnej linii
        const std::string& file = norm(I->curFile);
        size_t depth = I->frames.size();
        bool sameSpot = lastLine == s->line && lastFile == file && lastDepth == depth;
        if (!sameSpot) lastLine = -1;
        bool moved = !sameSpot || s == lastNode;   // ta sama linia: tylko kolejne wykonanie tej samej instrukcji (pętla)
        if (!moved) return;
        switch (mode) {
            case Mode::Pause: stop("pause", s, env); return;
            case Mode::StepIn: stop("step", s, env); return;
            case Mode::StepOver: if (depth <= stepDepth) { stop("step", s, env); return; } break;
            case Mode::StepOut: if (depth < stepDepth) { stop("step", s, env); return; } break;
            case Mode::Run: break;
        }
        auto it = breakpoints.find(file);
        if (it == breakpoints.end()) return;
        for (auto& bp : it->second) {
            if (bp.line != s->line) continue;
            if (!conditionTrue(bp.condition, env)) continue;
            stop("breakpoint", s, env);
            return;
        }
    }

    // ---------------------------------------------------------------- zmienne i wyrażenia
    Value evalText(const std::string& text, const EnvRef& env) {
        Lexer lx(text, "<debug>");
        Parser ps(lx.run(), "<debug>");
        Node* e = ps.parseSingleExpr();
        return I->eval(e, env);
    }

    int addRef(VarRef r) { refs.push_back(std::move(r)); return (int)refs.size(); }

    Json variable(const std::string& name, const Value& v) {
        Json j = Json::obj();
        j.set("name", name);
        std::string r;
        try { r = I->repr(v); } catch (...) { r = "<?>"; }
        if (r.size() > 400) r = r.substr(0, 400) + "...";
        j.set("value", r);
        j.set("type", I->typeName(v));
        int ref = 0;
        if (isKind(v, Kind::List) || isKind(v, Kind::Tuple) || isKind(v, Kind::Dict) || isKind(v, Kind::Set) ||
            isKind(v, Kind::Instance) || isKind(v, Kind::Complex) || isKind(v, Kind::Group)) {
            bool nonEmpty = I->truthy(v) || isKind(v, Kind::Instance) || isKind(v, Kind::Complex);
            if (nonEmpty) ref = addRef(VarRef{VarRef::Value_, nullptr, false, v});
        }
        j.set("variablesReference", ref);
        return j;
    }

    Json children(const VarRef& r) {
        Json out = Json::arr();
        if (r.kind == VarRef::Scope) {
            std::set<int> seen;
            for (Env* e = r.env.get(); e; e = e->parent.get()) {
                if (e == I->builtins.get()) break;
                if (r.globals && !e->module && e->parent && e->parent.get() != I->builtins.get()) continue;
                for (auto& var : e->vars) {
                    if (!seen.insert(var.name).second) continue;
                    if (r.globals && (isKind(var.v, Kind::Module) || isKind(var.v, Kind::Builtin))) continue;
                    const std::string& n = nameOf(var.name);
                    if (n.rfind("__", 0) == 0) continue;
                    out.push(variable(n, var.v));
                }
                if (!r.globals && e->boundary) break;
            }
            return out;
        }
        const Value& v = r.value;
        size_t limit = 1000;
        if (isKind(v, Kind::List) || isKind(v, Kind::Tuple)) {
            auto& items = isKind(v, Kind::List) ? as<ListObj>(v)->items : as<TupleObj>(v)->items;
            for (size_t i = 0; i < items.size() && i < limit; i++) {
                std::string n = "[" + std::to_string(i) + "]";
                if (isKind(v, Kind::Tuple) && i < as<TupleObj>(v)->names.size() && as<TupleObj>(v)->names[i] >= 0) n = nameOf(as<TupleObj>(v)->names[i]);
                out.push(variable(n, items[i]));
            }
        } else if (isKind(v, Kind::Dict)) {
            size_t i = 0;
            as<DictObj>(v)->each([&](const Value& k, const Value& x) { if (i++ < limit) out.push(variable(I->repr(k), x)); });
        } else if (isKind(v, Kind::Set)) {
            size_t i = 0;
            as<SetObj>(v)->d.each([&](const Value& k, const Value&) { if (i < limit) out.push(variable("[" + std::to_string(i++) + "]", k)); });
        } else if (isKind(v, Kind::Instance)) {
            for (auto& f : as<InstanceObj>(v)->fields) out.push(variable(nameOf(f.first), f.second));
        } else if (isKind(v, Kind::Complex)) {
            out.push(variable("real", Value::flt(as<ComplexObj>(v)->re)));
            out.push(variable("imag", Value::flt(as<ComplexObj>(v)->im)));
        } else if (isKind(v, Kind::Group)) {
            out.push(variable("key", as<GroupObj>(v)->key));
            out.push(variable("items", mkList(as<GroupObj>(v)->items)));
        }
        return out;
    }

    // ---------------------------------------------------------------- polecenia wspólne
    bool handleCommon(const Json& req) {
        std::string cmd = req["command"].str();
        const Json& a = req["arguments"];
        if (cmd == "setBreakpoints") {
            std::string path = normPath(a["source"]["path"].str());
            auto& list = breakpoints[path];
            list.clear();
            Json out = Json::arr();
            const Json& bps = a["breakpoints"];
            for (auto& bp : bps.a) {
                Breakpoint b{(int)bp["line"].num(), bp["condition"].str(), nextBpId++};
                list.push_back(b);
                Json o = Json::obj();
                o.set("id", b.id);
                o.set("verified", true);
                o.set("line", b.line);
                out.push(o);
            }
            Json body = Json::obj();
            body.set("breakpoints", out);
            respond(req, body);
            return true;
        }
        if (cmd == "setExceptionBreakpoints") {
            breakRaised = breakUncaught = false;
            for (auto& f : a["filters"].a) {
                if (f.str() == "raised") breakRaised = true;
                if (f.str() == "uncaught") breakUncaught = true;
            }
            Json body = Json::obj();
            body.set("breakpoints", Json::arr());
            respond(req, body);
            return true;
        }
        if (cmd == "exceptionInfo") {
            Json body = Json::obj();
            if (lastExc.isNone()) { respond(req, Json::obj(), false, "brak wyjątku"); return true; }
            body.set("exceptionId", I->typeName(lastExc));
            std::string m;
            try { m = I->str(lastExc); } catch (...) {}
            body.set("description", m);
            body.set("breakMode", breakRaised ? "always" : "unhandled");
            Json det = Json::obj();
            det.set("typeName", I->typeName(lastExc));
            det.set("message", m);
            std::string trace;
            try { trace = I->formatException(lastExc); } catch (...) {}
            det.set("stackTrace", trace);
            body.set("details", det);
            respond(req, body);
            return true;
        }
        if (cmd == "setFunctionBreakpoints") {
            Json body = Json::obj();
            body.set("breakpoints", Json::arr());
            respond(req, body);
            return true;
        }
        if (cmd == "threads") {
            Json t = Json::obj();
            t.set("id", 1);
            t.set("name", "main");
            Json body = Json::obj();
            body.set("threads", Json::arr().push(t));
            respond(req, body);
            return true;
        }
        if (cmd == "stackTrace") {
            Json frames = Json::arr();
            for (size_t i = 0; i < stack.size(); i++) {
                Json f = Json::obj();
                f.set("id", (int)i + 1);
                f.set("name", stack[i].name);
                Json src = Json::obj();
                src.set("path", stack[i].file);
                auto fn = fs::u8path(stack[i].file).filename().u8string();
                src.set("name", std::string(fn.begin(), fn.end()));
                f.set("source", src);
                f.set("line", stack[i].line);
                f.set("column", 1);
                frames.push(f);
            }
            Json body = Json::obj();
            body.set("stackFrames", frames);
            body.set("totalFrames", (int)stack.size());
            respond(req, body);
            return true;
        }
        if (cmd == "scopes") {
            int fid = (int)a["frameId"].num() - 1;
            Json scopes = Json::arr();
            if (fid >= 0 && fid < (int)stack.size() && stack[fid].env) {
                Json loc = Json::obj();
                loc.set("name", L("Lokalne", "Locals"));
                loc.set("variablesReference", addRef(VarRef{VarRef::Scope, stack[fid].env, false, Value()}));
                loc.set("expensive", false);
                scopes.push(loc);
                if (fid + 1 < (int)stack.size() || !I->frames.empty()) {
                    Json glob = Json::obj();
                    glob.set("name", L("Globalne", "Globals"));
                    glob.set("variablesReference", addRef(VarRef{VarRef::Scope, moduleEnv ? moduleEnv : stack.back().env, true, Value()}));
                    glob.set("expensive", false);
                    scopes.push(glob);
                }
            }
            Json body = Json::obj();
            body.set("scopes", scopes);
            respond(req, body);
            return true;
        }
        if (cmd == "variables") {
            int ref = (int)a["variablesReference"].num();
            Json body = Json::obj();
            body.set("variables", ref >= 1 && ref <= (int)refs.size() ? children(refs[ref - 1]) : Json::arr());
            respond(req, body);
            return true;
        }
        if (cmd == "evaluate") {
            int fid = (int)a["frameId"].num() - 1;
            EnvRef env = fid >= 0 && fid < (int)stack.size() ? stack[fid].env : moduleEnv;
            if (!env) { respond(req, Json::obj(), false, L("brak kontekstu (program nie jest wstrzymany)", "no context (program is not paused)")); return true; }
            std::string expr = a["expression"].str();
            OutputHook saved = g_outputHook;
            DebugHook savedHook = g_debugHook;
            g_debugHook = nullptr;   // bez zatrzymań podczas obliczania wyrażenia
            try {
                Value v;
                try {
                    v = evalText(expr, env);
                } catch (SyntaxError&) {
                    if (a["context"].str() != "repl") throw;
                    Node* prog = parseSource(expr, "<debug>", true);   // instrukcje w konsoli debugowania
                    I->execStatements(prog, env);
                }
                g_debugHook = savedHook;
                Json body = variable("", v);
                body.set("result", body["value"].str());
                respond(req, body);
            } catch (AxThrow& e) {
                g_debugHook = savedHook;
                I->frames.resize(std::min(I->frames.size(), stackDepthAtStop()));
                respond(req, Json::obj(), false, I->formatException(e.exc));
            } catch (SyntaxError& se) {
                g_debugHook = savedHook;
                respond(req, Json::obj(), false, tr("błąd składni") + ": " + tr(se.what()));
            }
            g_outputHook = saved;
            return true;
        }
        if (cmd == "source") { respond(req, Json::obj(), false, "brak źródła"); return true; }
        if (cmd == "disconnect" || cmd == "terminate") {
            respond(req);
            disconnected = true;
            return true;
        }
        return false;
    }

    size_t stackDepthAtStop() { return stack.empty() ? 0 : stack.size() - 1; }
};

Debugger* g_dbg = nullptr;

void hookStatement(Node* s, const EnvRef& env) { g_dbg->onStatement(s, env); }
void hookOutput(const std::string& text, bool isErr) { g_dbg->output(text, isErr ? "stderr" : "stdout"); }

} // namespace

int runDebugAdapter(Interp& I) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    Debugger dbg;
    dbg.I = &I;
    g_dbg = &dbg;
    std::thread reader([&] {
        std::string body;
        while (readMessage(body)) {
            Json m = Json::parse(body);
            std::lock_guard<std::mutex> lk(dbg.mu);
            dbg.queue.push_back(std::move(m));
            dbg.hasMessages = true;
            dbg.cv.notify_all();
        }
        std::lock_guard<std::mutex> lk(dbg.mu);
        dbg.inputClosed = true;
        dbg.cv.notify_all();
    });
    reader.detach();

    // ---- przygotowanie: initialize, setBreakpoints, launch, configurationDone
    while (!(dbg.launched && dbg.configured)) {
        Json req = dbg.pop(true);
        if (req.isNull()) return 0;
        std::string cmd = req["command"].str();
        if (cmd == "initialize") {
            Json caps = Json::obj();
            caps.set("supportsConfigurationDoneRequest", true);
            caps.set("supportsConditionalBreakpoints", true);
            caps.set("supportsEvaluateForHovers", true);
            caps.set("supportsTerminateRequest", true);
            caps.set("supportsExceptionInfoRequest", true);
            Json filters = Json::arr();
            Json f1 = Json::obj();
            f1.set("filter", "uncaught"); f1.set("label", tr("Nieobsłużone wyjątki")); f1.set("default", true);
            Json f2 = Json::obj();
            f2.set("filter", "raised"); f2.set("label", tr("Wszystkie zgłoszone wyjątki")); f2.set("default", false);
            filters.push(f1);
            filters.push(f2);
            caps.set("exceptionBreakpointFilters", filters);
            dbg.respond(req, caps);
            dbg.event("initialized");
        } else if (cmd == "launch") {
            const Json& a = req["arguments"];
            dbg.program = a["program"].str();
            for (auto& x : a["args"].a) dbg.args.push_back(x.str());
            dbg.stopOnEntry = a["stopOnEntry"].t == Json::T::Bool && a["stopOnEntry"].b;
            dbg.launched = true;
            dbg.respond(req);
        } else if (cmd == "configurationDone") {
            dbg.configured = true;
            dbg.respond(req);
        } else if (cmd == "disconnect" || cmd == "terminate") {
            dbg.respond(req);
            return 0;
        } else if (!dbg.handleCommon(req)) {
            dbg.respond(req, Json::obj(), false, "nieobsługiwane przed uruchomieniem: " + cmd);
        }
    }

    // ---- uruchomienie programu
    if (dbg.stopOnEntry) dbg.mode = Mode::StepIn;
    g_outputHook = hookOutput;
    g_debugHook = hookStatement;
    g_raiseHook = [](const Value& exc, bool uncaught) { if (g_dbg) g_dbg->onRaise(exc, uncaught); };
    g_inputHook = [](const std::string& prompt, std::string& line) { return g_dbg ? g_dbg->onInput(prompt, line) : false; };
    I.argv.clear();
    I.argv.push_back(dbg.program);
    for (auto& a : dbg.args) I.argv.push_back(a);
    int code = 0;
    std::string src;
    if (!readAllFile(dbg.program, src)) {
        dbg.output(tr("nie można otworzyć pliku '") + dbg.program + "'\n", "stderr");
        code = 2;
    } else {
        // jak Interp::runFile, ale błędy trafiają do konsoli debugowania
        std::string dir = dbg.program;
        size_t sl = dir.find_last_of("/\\");
        I.scriptDir = sl == std::string::npos ? "." : dir.substr(0, sl);
        auto mod = std::make_shared<ModuleObj>("__main__");
        mod->env = I.makeModuleEnv(dbg.program, mod.get());
        I.modules["__main__"] = Value::obj(mod);
        mod->env->define(intern("__name__"), mkStr("__main__"));
        dbg.moduleEnv = mod->env;
        try {
            I.runModuleSource(src, dbg.program, mod->env);
            Var* mainVar = mod->env->find(intern("main"));
            if (mainVar && isKind(mainVar->v, Kind::Function)) {
                auto* f = as<FunctionObj>(mainVar->v);
                Args a;
                if (!f->decl->params.empty()) {
                    std::vector<Value> av;
                    for (auto& s : I.argv) av.push_back(mkStr(s));
                    a.pos.push_back(mkList(av));
                }
                Value r = I.callFunction(f, a, nullptr);
                if (r.isInt()) code = (int)r.i;
            }
        } catch (AxThrow& e) {
            dbg.output(I.formatException(e.exc) + "\n", "stderr");
            code = 1;
        } catch (SyntaxError& se) {
            dbg.output(se.file + ":" + std::to_string(se.line) + ":" + std::to_string(se.col) + ": " + tr("błąd składni") + ": " +
                       tr(se.what()) + "\n", "stderr");
            code = 1;
        } catch (ExitRequest& ex) {
            code = ex.code;
        }
    }
    g_debugHook = nullptr;
    g_raiseHook = nullptr;
    g_inputHook = nullptr;
    g_outputHook = nullptr;
    if (!dbg.disconnected) {
        Json b = Json::obj();
        b.set("exitCode", code);
        dbg.event("exited", b);
        dbg.event("terminated");
        // czekamy na disconnect
        for (;;) {
            Json req = dbg.pop(true);
            if (req.isNull()) break;
            std::string cmd = req["command"].str();
            if (cmd == "disconnect" || cmd == "terminate") { dbg.respond(req); break; }
            if (!dbg.handleCommon(req)) dbg.respond(req, Json::obj(), false, "program zakończony");
        }
    }
    std::fflush(stdout);
    std::_Exit(code);   // wątek czytający może wciąż czekać na stdin
}

} // namespace ax
