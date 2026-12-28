// Axiom — testy własności: test "nazwa" (xs: List<int>, k: int in 1 to 9) where k != 3 { ... }
//
// Ciało wykonuje się wiele razy (--trials, domyślnie 100) dla losowych danych. Dane powstają z taśmy liczb: generator
// typu pobiera z niej kolejne losy, a los 0 zawsze oznacza najprostszy wybór (0, pusty tekst, koniec listy). Po błędzie
// zmniejszamy samą taśmę — usuwamy i zerujemy jej fragmenty — i odtwarzamy z niej dane, więc to samo upraszczanie
// działa dla każdego typu, także dla klas, i nigdy nie daje danych spoza zadanego zbioru ani warunku where.
// Ziarno jest stałe (0), więc przebieg jest powtarzalny; --seed N zmienia dane, --seed random losuje ziarno.
#include "fast.h"
#include "check.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>

namespace ax {

namespace {

struct Tape {
    std::vector<uint64_t> data;
    size_t pos = 0;
    uint64_t rng = 0;
    bool random = true;
    uint64_t draw(uint64_t max) {              // liczba 0..max
        uint64_t v = 0;
        if (pos < data.size()) v = data[pos];
        else {
            if (random) {                      // splitmix64
                uint64_t z = (rng += 0x9E3779B97F4A7C15ull);
                z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
                z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
                v = z ^ (z >> 31);
                if (max != UINT64_MAX) v %= max + 1;
            }
            data.push_back(v);
        }
        if (v > max) v = max;
        data[pos++] = v;
        return v;
    }
};

struct Generator {
    Interp& I;
    Tape& t;
    int depth = 0;

    int64_t integer(int64_t lo, int64_t hi) {  // najczęściej małe liczby, czasem skrajne
        static const uint64_t span[] = {10, 100, 100000, (uint64_t)INT64_MAX};
        uint64_t cls = t.draw(9);
        uint64_t mag = t.draw(span[cls < 5 ? 0 : cls < 8 ? 1 : cls < 9 ? 2 : 3]);
        bool neg = lo < 0 && t.draw(1) == 1;
        if (neg) return mag > (uint64_t)-(lo + 1) + 1 ? lo : (int64_t)(0 - mag);
        return mag > (uint64_t)hi ? hi : (int64_t)mag;
    }
    double real() {                            // bez nan i nieskończoności
        uint64_t cls = t.draw(9);
        double v;
        if (cls < 4) v = (double)t.draw(100);
        else if (cls < 8) { v = (double)t.draw(100000); v /= (double)(1 + t.draw(999)); }
        else { v = (double)t.draw((1ull << 53) - 1); v = std::ldexp(v, (int)t.draw(400) - 200); }
        return t.draw(1) ? -v : v;
    }
    size_t length(size_t max) { size_t n = 0; while (n < max && t.draw(7) != 0) n++; return n; }
    std::string text() {
        std::string s;
        static const char* rare[] = {"ą", "ł", "Ż", "é", "ß", "漢", "😀", "\n", "\t", "\"", "'", "\\", "{", "}", "%", "\xC2\xA0"};
        while (s.size() < 200 && t.draw(7) != 0) {
            uint64_t cls = t.draw(9);
            if (cls < 6) s += (char)('a' + t.draw(25));
            else if (cls < 9) s += (char)(' ' + t.draw(94));
            else s += rare[t.draw(15)];
        }
        return s;
    }
    Value object(ClassObj* c, const Value& cls, const EnvRef& env) {
        if (c->flavor == ClassFlavor::Enum) {
            if (c->enumMembers.empty()) I.raise("TypeError", "test: enum '" + c->name + "' nie ma wariantów bez danych do wylosowania");
            return c->enumMembers[(size_t)t.draw(c->enumMembers.size() - 1)];
        }
        if (++depth > 6) I.raise("TypeError", "test: typ '" + c->name + "' jest rekurencyjny — podaj zbiór wartości: nazwa in [...]");
        Args a;
        const Value* init = c->lookup(intern("__init__"));
        if (init && isKind(*init, Kind::Function)) {
            FuncDecl* d = as<FunctionObj>(*init)->decl;
            const EnvRef& e = as<FunctionObj>(*init)->closure;
            for (size_t i = 1; i < d->params.size(); i++) {
                const Param& p = d->params[i];
                if (p.kind != ParamKind::Normal || (!p.type && p.deflt)) break;
                a.pos.push_back(value(p.type, e, nameOf(p.name)));
            }
        } else {
            for (auto it = c->mro.rbegin(); it != c->mro.rend(); ++it)
                for (auto& f : (*it)->fields) {
                    if (c->flavor != ClassFlavor::Struct) break;
                    a.pos.push_back(value(f.type, env, nameOf(f.name)));
                }
        }
        depth--;
        return I.call(cls, a);
    }
    Value value(TypeNode* ty, const EnvRef& env, const std::string& what) {
        auto unknown = [&](const std::string& n) {
            I.raise("TypeError", "test: nie umiem wylosować wartości typu '" + n + "' dla '" + what + "' — podaj zbiór: " + what + " in [...]");
        };
        if (!ty) unknown("?");
        if (ty->optional && t.draw(3) == 0) return Value();
        if (!ty->alts.empty()) return value(ty->alts[(size_t)t.draw(ty->alts.size() - 1)], env, what);
        const std::string& n = ty->name;
        auto arg = [&](size_t i) { return i < ty->args.size() ? ty->args[i] : nullptr; };
        if (n == "int" || n == "i64") return Value::integer(integer(INT64_MIN, INT64_MAX));
        if (n == "i32") return Value::integer(integer(INT32_MIN, INT32_MAX));
        if (n == "i16") return Value::integer(integer(INT16_MIN, INT16_MAX));
        if (n == "i8") return Value::integer(integer(INT8_MIN, INT8_MAX));
        if (n == "u8") return Value::integer(integer(0, 255));
        if (n == "u16") return Value::integer(integer(0, 65535));
        if (n == "u32") return Value::integer(integer(0, UINT32_MAX));
        if (n == "u64" || n == "usize") return Value::integer(integer(0, INT64_MAX));
        if (n == "float" || n == "f64" || n == "f32") return Value::flt(n == "f32" ? (double)(float)real() : real());
        if (n == "bool") return Value::boolean(t.draw(1) == 1);
        if (n == "str" || n == "string") return mkStr(text());
        if (n == "none") return Value();
        if (n == "bytes") { std::string s; for (size_t k = length(64); k > 0; k--) s += (char)t.draw(255); return mkBytes(s); }
        if (n == "list" || n == "List" || n == "Iterable") {
            std::vector<Value> v;
            while (v.size() < 60 && t.draw(7) != 0) v.push_back(value(arg(0), env, what));
            return mkList(std::move(v));
        }
        if (n == "set" || n == "Set") {
            auto s = makeObj<SetObj>();
            for (int k = 0; k < 60 && t.draw(7) != 0; k++) s->d.set(value(arg(0), env, what), Value());
            return Value::obj(s);
        }
        if (n == "dict" || n == "Dict") {
            Value d = mkDict();
            for (int k = 0; k < 60 && t.draw(7) != 0; k++) {
                Value key = value(arg(0), env, what);
                as<DictObj>(d)->set(key, value(arg(1), env, what));
            }
            return d;
        }
        if (n == "tuple" || n == "Tuple") {
            std::vector<Value> v;
            for (auto* a : ty->args) v.push_back(value(a, env, what));
            return mkTuple(std::move(v));
        }
        for (Env* e = env.get(); e; e = e->parent.get())
            if (Var* v = e->find(intern(n))) {
                Value keep = v->v;
                if (isKind(keep, Kind::TypeAlias)) { auto* al = as<TypeAliasObj>(keep); return value(al->type, al->env ? al->env : env, what); }
                if (isKind(keep, Kind::Class) && as<ClassObj>(keep)->flavor != ClassFlavor::Builtin && as<ClassObj>(keep)->flavor != ClassFlavor::Interface)
                    return object(as<ClassObj>(keep), keep, env);
                break;
            }
        unknown(n);
        return Value();
    }
    Value pick(const Value& set, const std::string& what) {
        if (isKind(set, Kind::Range)) {
            auto* r = as<RangeObj>(set);
            int64_t n = r->length();
            if (n > 0) return Value::integer(r->start + (int64_t)t.draw((uint64_t)n - 1) * r->step);
        } else {
            auto v = I.toVector(set);
            if (!v.empty()) return v[(size_t)t.draw(v.size() - 1)];
        }
        I.raise("ValueError", "test: pusty zbiór wartości dla '" + what + "'");
    }
};

struct Outcome { bool ran = false; std::string type, error, args; };

} // namespace

// Zwraca opis błędu z najprostszym znalezionym przykładem albo pusty tekst.
std::string Interp::runProperty(Node* n, const EnvRef& env, const std::string& name, const std::string& path) {
    auto once = [&](Tape& tape) {
        Outcome o;
        tape.pos = 0;
        EnvRef e = newEnv(env);
        const size_t fr = frames.size();
        bool body = false;
        curLine = n->line;
        try {
            Generator g{*this, tape};
            for (auto& p : n->fn->params) {
                const std::string pn = nameOf(p.name);
                Value v = p.deflt ? g.pick(eval(p.deflt, e), pn) : g.value(p.type, e, pn);
                if (p.type) v = coerce(v, p.type, e, pn.c_str());
                o.args += (o.args.empty() ? "" : ", ") + pn + " = " + repr(v);     // przed ciałem, które może zmienić dane
                e->define(p.name, v);
            }
            if (n->b && !truthy(eval(n->b, e))) { tape.data.resize(tape.pos); return o; }
            o.ran = body = true;
            Sig r = execBlock(n->a, e, true);
            (void)r;
        } catch (AxThrow& ex) {
            o.ran = true;
            o.type = (body ? "" : "!") + typeName(ex.exc);        // "!" = błąd w przygotowaniu danych, nie w teście
            o.error = formatException(ex.exc);
        }
        frames.resize(fr);
        handling.clear();
        tape.data.resize(tape.pos);
        return o;
    };
    uint64_t base = propSeed * 0x9E3779B97F4A7C15ull;
    for (unsigned char c : name) base = (base ^ c) * 1099511628211ull;
    int done = 0;
    for (int64_t tried = 0; done < propTrials; tried++) {
        if (tried >= (int64_t)propTrials * 20 && done * 20 < tried)
            return "ValueError: " + tr("test: warunek where spełniło tylko ") + std::to_string(done) + "/" + std::to_string(tried) + tr(" losowań — zawęź dane (nazwa in zbiór)");
        Tape t;
        t.rng = base + (uint64_t)tried * 0xD1B54A32D192ED03ull;
        Outcome bad = once(t);
        if (!bad.ran) continue;
        done++;
        if (bad.type.empty()) continue;
        if (bad.type[0] == '!') return bad.error;
        // upraszczanie: taśma krótsza, a przy równej długości mniejsza leksykograficznie
        std::vector<uint64_t> best = t.data;
        const auto t0 = std::chrono::steady_clock::now();
        int runs = 0;
        auto better = [&](std::vector<uint64_t> d) {
            if (runs >= 5000 || std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) return false;
            runs++;
            Tape c;
            c.random = false;
            c.data = std::move(d);
            Outcome o = once(c);
            if (o.type != bad.type) return false;
            if (c.data.size() > best.size() || (c.data.size() == best.size() && !(c.data < best))) return false;
            best = c.data;
            bad = o;
            return true;
        };
        for (bool progress = true; progress;) {
            progress = false;
            for (uint64_t v : std::set<uint64_t>(best.begin(), best.end())) {      // równe wartości naraz (np. powtórzony element)
                std::vector<uint64_t> d = best;
                std::replace(d.begin(), d.end(), v, (uint64_t)0);
                if (v && better(d)) progress = true;
            }
            for (size_t len : {32, 16, 8, 4, 3, 2, 1})
                for (size_t i = 0; i + len <= best.size();) {
                    std::vector<uint64_t> d = best;
                    d.erase(d.begin() + (ptrdiff_t)i, d.begin() + (ptrdiff_t)(i + len));
                    if (better(d)) progress = true; else i++;
                }
            for (size_t i = 0; i < best.size(); i++) {
                if (best[i] == 0) continue;
                std::vector<uint64_t> d = best;
                d[i] = 0;
                if (better(d)) { progress = true; continue; }
                uint64_t lo = 0;                                  // najmniejsza wartość, która wciąż daje błąd
                while (i < best.size() && best[i] - lo > 1) {
                    uint64_t mid = lo + (best[i] - lo) / 2;
                    d = best;
                    d[i] = mid;
                    if (better(d)) progress = true; else lo = mid;
                }
            }
        }
        std::string cmd = "axiom test " + path + " --filter \"" + name + "\"";
        if (propSeed) cmd += " --seed " + std::to_string(propSeed);
        if (propTrials != 100) cmd += " --trials " + std::to_string(propTrials);
        return bad.error + "\n" + tr("najprostszy przykład: ") + bad.args + "\n" + tr("znaleziony w próbie ") + std::to_string(done) +
               tr("; powtórz: ") + cmd;
    }
    return "";
}

} // namespace ax
