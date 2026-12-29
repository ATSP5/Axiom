// Axiom — planista zadań (etap 4): spawn / async / await na włóknach, kanały i prymitywy synchronizacji.
// Zadania są lekkie (każde ma własne włókno i własny stos wywołań interpretera) i przełączają się
// kooperacyjnie w punktach oczekiwania: await, join, sleep, Channel.send/recv, Mutex.lock, Semaphore...
// Planista działa na jednym wątku systemowym, więc kod interpretowany nie wymaga blokad na danych;
// obliczenia na wielu rdzeniach zapewniają @parallel / parallel for w kodzie @jit oraz operacje macierzowe.
#include "native.h"
#include <chrono>
#include <deque>
#include <thread>

namespace ax {

using namespace nat;

namespace {

double nowSec() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct TaskRt {
    std::shared_ptr<Coroutine> co;
    std::vector<Frame> frames;
    std::vector<std::vector<std::pair<Node*, EnvRef>>*> defers;
    std::vector<Value> handling;
    std::vector<GeneratorObj*> gens;
    VmStack vs;
    std::function<bool()> pred;   // warunek wznowienia (puste = gotowe)
    double wakeAt = 0;            // najwcześniejszy czas, w którym warunek może się spełnić (0 = brak)
};

struct Sched {
    std::deque<Ptr<TaskObj>> queue;      // zadania zawieszone (gotowe i czekające)
    std::vector<TaskObj*> running;                   // stos aktualnie wykonywanych zadań
    std::vector<Ptr<TaskObj>> failed;    // zakończone wyjątkiem (do raportu, jeśli nikt nie odebrał)
    int64_t created = 0;
};
Sched g_s;

TaskRt* rt(TaskObj* t) { return static_cast<TaskRt*>(t->rt.get()); }

void resumeTask(Interp& I, const Ptr<TaskObj>& t) {
    TaskRt* r = rt(t.get());
    std::swap(I.frames, r->frames);
    std::swap(I.deferStack, r->defers);
    std::swap(I.handling, r->handling);
    std::swap(I.genStack, r->gens);
    std::swap(I.vs, r->vs);
    int sl = I.curLine, slab = I.sigLabel;
    const std::string* sf = I.curFile;
    Value sr = I.retVal;
    Sig ss = I.sig;
    r->pred = nullptr;
    r->wakeAt = 0;
    g_s.running.push_back(t.get());
    coResume(r->co.get());
    g_s.running.pop_back();
    std::swap(I.frames, r->frames);
    std::swap(I.deferStack, r->defers);
    std::swap(I.handling, r->handling);
    std::swap(I.genStack, r->gens);
    std::swap(I.vs, r->vs);
    I.curLine = sl; I.curFile = sf; I.retVal = sr; I.sig = ss; I.sigLabel = slab;
    if (r->co->done) {
        std::exception_ptr err = r->co->error;
        t->done = true;
        t->rt.reset();
        if (t->failed) g_s.failed.push_back(t);
        if (err) std::rethrow_exception(err);   // exit(), błąd wewnętrzny
    } else {
        g_s.queue.push_back(t);
    }
}

// Wznawia jedno zadanie, którego warunek jest spełniony. false = żadne nie może ruszyć.
bool runOne(Interp& I) {
    for (size_t i = 0; i < g_s.queue.size(); i++) {
        auto t = g_s.queue[i];
        TaskRt* r = rt(t.get());
        if (!r->pred || t->cancelRequested || r->pred()) {
            // minął termin kilku zadań naraz (program był zajęty): pierwsze jest to z najwcześniejszym terminem
            if (r->pred && !t->cancelRequested && r->wakeAt > 0 && r->wakeAt <= nowSec())
                for (size_t k = i + 1; k < g_s.queue.size(); k++) {
                    TaskRt* q = rt(g_s.queue[k].get());
                    if (q->pred && q->wakeAt > 0 && q->wakeAt < rt(t.get())->wakeAt && q->pred()) { i = k; t = g_s.queue[k]; }
                }
            g_s.queue.erase(g_s.queue.begin() + (std::ptrdiff_t)i);
            resumeTask(I, t);
            return true;
        }
    }
    return false;
}

double nextWake() {
    double w = 0;
    for (auto& t : g_s.queue) {
        double x = rt(t.get())->wakeAt;
        if (x > 0 && (w == 0 || x < w)) w = x;
    }
    return w;
}

void sleepUntil(double t) {
    std::fflush(stdout);
    double d = t - nowSec();
    if (d > 0) std::this_thread::sleep_for(std::chrono::duration<double>(d));
}

} // namespace

void schedWait(Interp& I, const std::function<bool()>& pred, double wakeAt) {
    for (;;) {
        if (pred()) return;
        TaskObj* cur = g_s.running.empty() ? nullptr : g_s.running.back();
        if (cur && coCurrent() == rt(cur)->co.get()) {
            TaskRt* r = rt(cur);
            r->pred = pred;
            r->wakeAt = wakeAt;
            coYield(r->co.get());
            if (cur->cancelRequested) {
                cur->cancelRequested = false;
                I.raise("CancelledError", "zadanie '" + cur->name + "' zostało anulowane");
            }
            continue;
        }
        // wątek główny (albo generator): sami napędzamy planistę
        if (runOne(I)) continue;
        double w = nextWake();
        if (wakeAt > 0 && (w == 0 || wakeAt < w)) w = wakeAt;
        if (w == 0) I.raise("RuntimeError", "zakleszczenie: wszystkie zadania czekają i żadne nie może zostać wznowione");
        sleepUntil(w);
    }
}

void schedSleep(Interp& I, double seconds) {
    if (seconds <= 0) {   // oddanie sterowania innym zadaniom
        if (!g_s.running.empty() && coCurrent() == rt(g_s.running.back())->co.get()) {
            bool first = true;
            schedWait(I, [&first] { bool r = !first; first = false; return r; }, 0);
        } else {
            while (runOne(I)) {
                bool anyReady = false;
                for (auto& t : g_s.queue) if (!rt(t.get())->pred) { anyReady = true; break; }
                if (!anyReady) break;
            }
        }
        return;
    }
    double until = nowSec() + seconds;
    schedWait(I, [until] { return nowSec() >= until; }, until);
}

Value schedSpawn(Interp& I, std::function<Value()> body, const std::string& name) {
    auto t = makeObj<TaskObj>();
    t->done = false;
    t->name = name.empty() ? "zadanie-" + std::to_string(++g_s.created) : name;
    auto r = std::make_shared<TaskRt>();
    TaskObj* tp = t.get();
    Interp* ip = &I;
    r->co = std::make_shared<Coroutine>([tp, ip, body]() {
        try {
            Value v = body();
            // spawn f() dla funkcji async: wynikiem jest wynik zadania wewnętrznego
            while (isKind(v, Kind::Task)) {
                auto inner = Ptr<TaskObj>(as<TaskObj>(v));
                TaskObj* in = inner.get();
                in->observed = true;
                try {
                    schedWait(*ip, [in] { return in->done; }, 0);
                } catch (AxThrow&) {   // anulowanie zadania zewnętrznego anuluje też wewnętrzne
                    if (!in->done) in->cancelRequested = true;
                    throw;
                }
                if (in->failed) throw AxThrow{in->error};
                v = in->result;
            }
            tp->result = v;
        } catch (AxThrow& e) {
            tp->failed = true;
            tp->error = e.exc;
        }
    });
    t->rt = r;
    resumeTask(I, t);   // start natychmiast: zadanie działa do pierwszego punktu oczekiwania
    return Value::obj(t);
}

Value schedAwait(Interp& I, const Value& v) {
    if (!isKind(v, Kind::Task)) return v;
    auto* t = as<TaskObj>(v);
    if (!t->done) {
        Value keep = v;
        schedWait(I, [t] { return t->done; }, 0);
    }
    t->observed = true;
    if (t->failed) throw AxThrow{t->error};
    return t->result;
}

// Koniec programu: pozostałe zadania dobiegają końca; zadania zablokowane na zawsze są porzucane.
void schedDrain(Interp& I) {
    for (;;) {
        if (g_s.queue.empty()) break;
        if (runOne(I)) continue;
        double w = nextWake();
        if (w == 0) break;
        sleepUntil(w);
    }
    for (auto& t : g_s.failed) {
        if (t->observed) continue;
        t->observed = true;
        std::fflush(stdout);
        std::fprintf(stderr, "%s '%s':\n%s\n", L("Nieodebrany wyjątek w zadaniu", "Unhandled exception in task"), t->name.c_str(),
                     I.formatException(t->error).c_str());
    }
    g_s.failed.clear();
}

bool schedActive() { return !g_s.queue.empty() || !g_s.running.empty(); }

// ---------------------------------------------------------------- Task: metody
Value taskMethod(Interp& I, const Value& self, const std::string& name, Args& a, bool& found) {
    found = true;
    auto* t = as<TaskObj>(self);
    if (name == "join" || name == "result") {
        if (!a.pos.empty() || a.getKw(intern("timeout"))) {
            double sec = argOrKw(a, 0, "timeout").num();
            double until = nowSec() + sec;
            schedWait(I, [t, until] { return t->done || nowSec() >= until; }, until);
            if (!t->done) I.raise("TimeoutError", "zadanie '" + t->name + "' nie zakończyło się w ciągu " + fmtFloat(sec) + " s");
        }
        return schedAwait(I, self);
    }
    if (name == "done") return Value::boolean(t->done);
    if (name == "failed") return Value::boolean(t->done && t->failed);
    if (name == "cancel") {
        if (t->done) return Value::boolean(false);
        t->cancelRequested = true;
        return Value::boolean(true);
    }
    if (name == "exception") {
        if (!t->done) schedWait(I, [t] { return t->done; }, 0);
        t->observed = true;
        return t->failed ? t->error : Value();
    }
    found = false;
    return Value();
}

namespace {

ClassObj *g_mutex, *g_chan, *g_atomic, *g_sem, *g_barrier, *g_event;

// ---------------------------------------------------------------- Mutex / RwLock
// licznik = Mutex(0);  with licznik as c { c.value += 1; }
Value mutexCtor(Interp& I, Value, Args& a) {
    Value m = newInst(I, g_mutex);
    F(m, "value") = a.pos.empty() ? Value() : a.pos[0];
    F(m, "__zajety__") = Value::boolean(false);
    return m;
}
Value mutexLock(Interp& I, Value self, Args&) {
    Value* locked = &F(self, "__zajety__");
    Value keep = self;
    schedWait(I, [locked] { return !locked->b; }, 0);
    F(self, "__zajety__") = Value::boolean(true);
    return self;
}
Value mutexTryLock(Interp&, Value self, Args&) {
    if (F(self, "__zajety__").b) return Value::boolean(false);
    F(self, "__zajety__") = Value::boolean(true);
    return Value::boolean(true);
}
Value mutexUnlock(Interp& I, Value self, Args&) {
    if (!F(self, "__zajety__").b) I.raise("RuntimeError", "Mutex.unlock(): muteks nie jest zablokowany");
    F(self, "__zajety__") = Value::boolean(false);
    return Value();
}
Value mutexExit(Interp&, Value self, Args&) {
    F(self, "__zajety__") = Value::boolean(false);
    return Value::boolean(false);
}
Value mutexLocked(Interp&, Value self, Args&) { return Value::boolean(F(self, "__zajety__").b); }
Value mutexRepr(Interp& I, Value self, Args&) {
    return mkStr("Mutex(" + I.repr(F(self, "value")) + (F(self, "__zajety__").b ? ", zablokowany)" : ")"));
}

// ---------------------------------------------------------------- Atomic
Value atomicCtor(Interp& I, Value, Args& a) {
    Value m = newInst(I, g_atomic);
    F(m, "value") = a.pos.empty() ? Value::integer(0) : a.pos[0];
    return m;
}
Value atomicLoad(Interp&, Value self, Args&) { return F(self, "value"); }
Value atomicStore(Interp& I, Value self, Args& a) { argCount(I, a, 1, 1, "Atomic.store"); F(self, "value") = a.pos[0]; return Value(); }
Value atomicSwap(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "Atomic.swap");
    Value old = F(self, "value");
    F(self, "value") = a.pos[0];
    return old;
}
Value atomicAdd(Interp& I, Value self, Args& a) {
    Value d = a.pos.empty() ? Value::integer(1) : a.pos[0];
    F(self, "value") = I.binop(OP_ADD, F(self, "value"), d);
    return F(self, "value");
}
Value atomicSub(Interp& I, Value self, Args& a) {
    Value d = a.pos.empty() ? Value::integer(1) : a.pos[0];
    F(self, "value") = I.binop(OP_SUB, F(self, "value"), d);
    return F(self, "value");
}
Value atomicCas(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "Atomic.compare_exchange");
    if (!I.equals(F(self, "value"), a.pos[0])) return Value::boolean(false);
    F(self, "value") = a.pos[1];
    return Value::boolean(true);
}
Value atomicUpdate(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "Atomic.update");
    F(self, "value") = I.call1(a.pos[0], F(self, "value"));
    return F(self, "value");
}
Value atomicRepr(Interp& I, Value self, Args&) { return mkStr("Atomic(" + I.repr(F(self, "value")) + ")"); }

// ---------------------------------------------------------------- Channel
// Channel() — bez bufora (send czeka na odbiorcę), Channel(n) — bufor na n elementów.
struct ChanView {
    ListObj* buf;
    Value* cap; Value* closed; Value* taken; Value* put;
};
ChanView cv(const Value& self) {
    return ChanView{as<ListObj>(F(self, "__bufor__")), &F(self, "__pojemnosc__"), &F(self, "__zamkniety__"), &F(self, "__odebrane__"),
                    &F(self, "__wyslane__")};
}
Value chanCtor(Interp& I, Value, Args& a) {
    Value c = newInst(I, g_chan);
    Value cap = argOrKw(a, 0, "capacity", Value::integer(0));
    if (!cap.isInt() || cap.i < 0) I.raise("ValueError", "Channel(): pojemność musi być liczbą całkowitą >= 0");
    F(c, "__bufor__") = mkList();
    F(c, "__pojemnosc__") = cap;
    F(c, "__zamkniety__") = Value::boolean(false);
    F(c, "__odebrane__") = Value::integer(0);
    F(c, "__wyslane__") = Value::integer(0);
    return c;
}
Value chanSend(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "Channel.send");
    ChanView c = cv(self);
    if (c.closed->b) I.raise("ChannelClosedError", "wysyłanie do zamkniętego kanału");
    int64_t cap = c.cap->i;
    if (cap > 0) {
        schedWait(I, [c, cap] { return c.closed->b || (int64_t)c.buf->items.size() < cap; }, 0);
        if (c.closed->b) I.raise("ChannelClosedError", "wysyłanie do zamkniętego kanału");
        c.buf->items.push_back(a.pos[0]);
        c.put->i++;
        return Value();
    }
    c.buf->items.push_back(a.pos[0]);
    int64_t mine = ++c.put->i;
    schedWait(I, [c, mine] { return c.taken->i >= mine || c.closed->b; }, 0);   // spotkanie z odbiorcą
    return Value();
}
bool chanTake(const ChanView& c, Value& out) {
    if (c.buf->items.empty()) return false;
    out = c.buf->items.front();
    c.buf->items.erase(c.buf->items.begin());
    c.taken->i++;
    return true;
}
Value chanRecv(Interp& I, Value self, Args& a) {
    ChanView c = cv(self);
    Value tv = argOrKw(a, 0, "timeout");
    double until = tv.isNone() ? 0 : nowSec() + tv.num();
    schedWait(I, [c, until] { return !c.buf->items.empty() || c.closed->b || (until > 0 && nowSec() >= until); }, until);
    Value out;
    if (chanTake(c, out)) return out;
    if (c.closed->b) I.raise("ChannelClosedError", "kanał jest zamknięty i pusty");
    I.raise("TimeoutError", "Channel.recv(): upłynął limit czasu");
}
Value chanTryRecv(Interp&, Value self, Args& a) {
    ChanView c = cv(self);
    Value out;
    if (chanTake(c, out)) return out;
    return a.pos.empty() ? Value() : a.pos[0];
}
Value chanTrySend(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "Channel.try_send");
    ChanView c = cv(self);
    if (c.closed->b || (int64_t)c.buf->items.size() >= std::max<int64_t>(c.cap->i, 1)) return Value::boolean(false);
    c.buf->items.push_back(a.pos[0]);
    c.put->i++;
    return Value::boolean(true);
}
Value chanClose(Interp&, Value self, Args&) { *cv(self).closed = Value::boolean(true); return Value(); }
Value chanClosed(Interp&, Value self, Args&) { return Value::boolean(cv(self).closed->b); }
Value chanLen(Interp&, Value self, Args&) { return Value::integer((int64_t)cv(self).buf->items.size()); }
Value chanIter(Interp&, Value self, Args&) { return self; }
Value chanNext(Interp& I, Value self, Args&) {
    ChanView c = cv(self);
    schedWait(I, [c] { return !c.buf->items.empty() || c.closed->b; }, 0);
    Value out;
    if (chanTake(c, out)) return out;
    I.raise("StopIteration", "kanał zamknięty");
}
Value chanRepr(Interp&, Value self, Args&) {
    ChanView c = cv(self);
    return mkStr(tr("Channel(pojemność=") + std::to_string(c.cap->i) + tr(", w buforze=") + std::to_string(c.buf->items.size()) +
                 (c.closed->b ? tr(", zamknięty)") : std::string(")")));
}

// ---------------------------------------------------------------- Semaphore / Barrier / Event
Value semCtor(Interp& I, Value, Args& a) {
    Value s = newInst(I, g_sem);
    Value n = argOrKw(a, 0, "value", Value::integer(1));
    if (!n.isInt() || n.i < 0) I.raise("ValueError", "Semaphore(): wartość musi być liczbą całkowitą >= 0");
    F(s, "__wolne__") = n;
    return s;
}
Value semAcquire(Interp& I, Value self, Args&) {
    Value* n = &F(self, "__wolne__");
    schedWait(I, [n] { return n->i > 0; }, 0);
    n->i--;
    return self;
}
Value semRelease(Interp&, Value self, Args&) { F(self, "__wolne__").i++; return Value(); }
Value semExit(Interp&, Value self, Args&) { F(self, "__wolne__").i++; return Value::boolean(false); }
Value semValue(Interp&, Value self, Args&) { return F(self, "__wolne__"); }

Value barrierCtor(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "Barrier");
    Value b = newInst(I, g_barrier);
    F(b, "__ile__") = Value::integer(argInt(I, a, 0, "Barrier"));
    F(b, "__czeka__") = Value::integer(0);
    F(b, "__runda__") = Value::integer(0);
    return b;
}
Value barrierWait(Interp& I, Value self, Args&) {
    Value* n = &F(self, "__ile__");
    Value* waiting = &F(self, "__czeka__");
    Value* round = &F(self, "__runda__");
    int64_t idx = waiting->i++;
    if (waiting->i >= n->i) { waiting->i = 0; round->i++; return Value::integer(idx); }
    int64_t my = round->i;
    schedWait(I, [round, my] { return round->i > my; }, 0);
    return Value::integer(idx);
}

Value eventCtor(Interp& I, Value, Args&) {
    Value e = newInst(I, g_event);
    F(e, "__ustawione__") = Value::boolean(false);
    return e;
}
Value eventSet(Interp&, Value self, Args&) { F(self, "__ustawione__") = Value::boolean(true); return Value(); }
Value eventClear(Interp&, Value self, Args&) { F(self, "__ustawione__") = Value::boolean(false); return Value(); }
Value eventIsSet(Interp&, Value self, Args&) { return F(self, "__ustawione__"); }
Value eventWait(Interp& I, Value self, Args& a) {
    Value* s = &F(self, "__ustawione__");
    Value tv = argOrKw(a, 0, "timeout");
    double until = tv.isNone() ? 0 : nowSec() + tv.num();
    schedWait(I, [s, until] { return s->b || (until > 0 && nowSec() >= until); }, until);
    return Value::boolean(s->b);
}

// ---------------------------------------------------------------- funkcje modułu zadania
std::vector<Value> taskList(Interp& I, Args& a) {
    return a.pos.size() == 1 && !isKind(a.pos[0], Kind::Task) ? I.toVector(a.pos[0]) : a.pos;
}

Value zSleep(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 1, "sleep");
    schedSleep(I, a.pos.empty() ? 0 : argNum(I, a, 0, "sleep"));
    return Value();
}
Value zYield(Interp& I, Value, Args&) { schedSleep(I, 0); return Value(); }
Value zSpawn(Interp& I, Value, Args& a) {
    if (a.pos.empty()) I.raise("TypeError", "spawn(funkcja, argumenty...): brak funkcji");
    Value f = a.pos[0];
    auto rest = std::make_shared<Args>();
    rest->pos.assign(a.pos.begin() + 1, a.pos.end());
    rest->kw = a.kw;
    Interp* ip = &I;
    return schedSpawn(I, [ip, f, rest]() { Args c = *rest; return ip->call(f, c); }, "");
}
// wait_any(zadania, timeout = none) -> indeks pierwszego zakończonego zadania (none po upływie czasu)
Value zWaitAny(Interp& I, Value, Args& a) {
    Value tv = kw(a, "timeout");
    std::vector<Value> ts = taskList(I, a);
    if (ts.empty()) I.raise("ValueError", "wait_any(): pusta lista zadań");
    double until = tv.isNone() ? 0 : nowSec() + tv.num();
    auto ready = [&ts]() -> int64_t {
        for (size_t i = 0; i < ts.size(); i++) if (!isKind(ts[i], Kind::Task) || as<TaskObj>(ts[i])->done) return (int64_t)i;
        return -1;
    };
    schedWait(I, [&ready, until] { return ready() >= 0 || (until > 0 && nowSec() >= until); }, until);
    int64_t r = ready();
    return r < 0 ? Value() : Value::integer(r);
}
// timeout(zadanie, sekundy): wynik zadania albo TimeoutError (zadanie zostaje anulowane)
Value zTimeout(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "timeout");
    if (!isKind(a.pos[0], Kind::Task)) return a.pos[0];
    auto* t = as<TaskObj>(a.pos[0]);
    double sec = argNum(I, a, 1, "timeout"), until = nowSec() + sec;
    schedWait(I, [t, until] { return t->done || nowSec() >= until; }, until);
    if (!t->done) {
        t->cancelRequested = true;
        t->observed = true;
        I.raise("TimeoutError", "zadanie '" + t->name + "' nie zakończyło się w ciągu " + fmtFloat(sec) + " s");
    }
    return schedAwait(I, a.pos[0]);
}
Value zPending(Interp&, Value, Args&) { return Value::integer((int64_t)g_s.queue.size()); }
Value zCurrent(Interp&, Value, Args&) {
    if (g_s.running.empty()) return Value();
    return mkStr(g_s.running.back()->name);
}
Value zRun(Interp& I, Value, Args& a) {   // run(zadanie_lub_funkcja): dla zgodności z asyncio.run
    argCount(I, a, 1, 1, "run");
    Value v = a.pos[0];
    if (!isKind(v, Kind::Task) && I.isCallable(v)) v = I.call0(v);
    return schedAwait(I, v);
}

} // namespace

// gather(zadania...) -> Task z listą wyników (czeka na wszystkie; pierwszy błąd jest błędem całości)
Value schedGather(Interp& I, Args& a) {
    std::vector<Value> ts = taskList(I, a);
    for (auto& x : ts) {
        if (!isKind(x, Kind::Task)) continue;
        auto* t = as<TaskObj>(x);
        if (!t->done) schedWait(I, [t] { return t->done; }, 0);
    }
    auto out = makeObj<TaskObj>();
    std::vector<Value> results;
    for (auto& x : ts) {
        if (isKind(x, Kind::Task)) {
            auto* t = as<TaskObj>(x);
            t->observed = true;
            if (t->failed) { out->failed = true; out->error = t->error; return Value::obj(out); }
            results.push_back(t->result);
        } else results.push_back(x);
    }
    out->result = mkList(results);
    return Value::obj(out);
}

void installSched(Interp& I, const EnvRef& builtins) {
    g_mutex = nativeClass(I, "Mutex", mutexCtor, {{"lock", mutexLock}, {"acquire", mutexLock}, {"try_lock", mutexTryLock},
                                                   {"unlock", mutexUnlock}, {"release", mutexUnlock}, {"locked", mutexLocked},
                                                   {"__enter__", mutexLock}, {"__exit__", mutexExit}, {"__repr__", mutexRepr},
                                                   {"read", mutexLock}, {"write", mutexLock}});
    g_atomic = nativeClass(I, "Atomic", atomicCtor, {{"load", atomicLoad}, {"get", atomicLoad}, {"store", atomicStore},
                                                     {"set", atomicStore}, {"swap", atomicSwap}, {"add", atomicAdd},
                                                     {"fetch_add", atomicAdd}, {"sub", atomicSub}, {"fetch_sub", atomicSub},
                                                     {"compare_exchange", atomicCas}, {"update", atomicUpdate}, {"__repr__", atomicRepr}});
    g_chan = nativeClass(I, "Channel", chanCtor, {{"send", chanSend}, {"recv", chanRecv}, {"receive", chanRecv},
                                                  {"try_recv", chanTryRecv}, {"try_send", chanTrySend}, {"close", chanClose},
                                                  {"closed", chanClosed}, {"__len__", chanLen}, {"__iter__", chanIter},
                                                  {"__next__", chanNext}, {"__repr__", chanRepr}});
    g_sem = nativeClass(I, "Semaphore", semCtor, {{"acquire", semAcquire}, {"release", semRelease}, {"__enter__", semAcquire},
                                                  {"__exit__", semExit}, {"value", semValue}});
    g_barrier = nativeClass(I, "Barrier", barrierCtor, {{"wait", barrierWait}});
    g_event = nativeClass(I, "Event", eventCtor, {{"set", eventSet}, {"clear", eventClear}, {"is_set", eventIsSet}, {"wait", eventWait}});
    builtins->define(intern("Mutex"), classVal(I, g_mutex));
    builtins->define(intern("RwLock"), classVal(I, g_mutex));
    builtins->define(intern("Atomic"), classVal(I, g_atomic));
    builtins->define(intern("Channel"), classVal(I, g_chan));
    builtins->define(intern("Semaphore"), classVal(I, g_sem));
    builtins->define(intern("Barrier"), classVal(I, g_barrier));
    builtins->define(intern("Event"), classVal(I, g_event));
}

Value schedModule(Interp& I) {
    return module("zadania", {{"sleep", fn("sleep", zSleep)}, {"yield_now", fn("yield_now", zYield)}, {"spawn", fn("spawn", zSpawn)},
                              {"gather", I.builtins->find(intern("gather"))->v}, {"wait_any", fn("wait_any", zWaitAny)},
                              {"timeout", fn("timeout", zTimeout)}, {"wait_for", fn("wait_for", zTimeout)},
                              {"pending", fn("pending", zPending)}, {"current", fn("current", zCurrent)}, {"run", fn("run", zRun)},
                              {"Mutex", classVal(I, g_mutex)}, {"RwLock", classVal(I, g_mutex)}, {"Atomic", classVal(I, g_atomic)},
                              {"Channel", classVal(I, g_chan)}, {"Semaphore", classVal(I, g_sem)}, {"Barrier", classVal(I, g_barrier)},
                              {"Event", classVal(I, g_event)}});
}

} // namespace ax
