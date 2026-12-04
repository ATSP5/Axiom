// Axiom — menedżer pakietów (axpm): projekty z plikiem axiom.toml, zależności lokalne (path) i z repozytoriów git,
// plik blokady axiom.lock, katalog .axiom/pakiety. Polecenia: axiom new / init / add / remove / install / update / deps.
//
//   [package]                       [dependencies]
//   name = "demo"                   narzedzia = { path = "../narzedzia" }
//   version = "0.1.0"               json5 = { git = "https://github.com/x/json5-ax", tag = "v1.2" }
//   main = "src/main.ax"
//
// Rejestr pakietów (etap 6) to katalog (lokalny albo udział sieciowy): <rejestr>/<nazwa>/<wersja>/ z kopią pakietu.
// Położenie: --registry KATALOG, [registry] path = "..." w axiom.toml, zmienna AXIOM_REGISTRY albo ~/.axiom/rejestr.
// Zależność z rejestru to zakres wersji (semver):  json5 = "^1.2"   /  mat = { version = "~0.3.1" }
//   "1.2" i "^1.2" — zgodne wersje (>=1.2.0, <2.0.0; dla 0.x: <0.(x+1).0), "~1.2.3" — >=1.2.3, <1.3.0,
//   "=1.2.3", ">=1.0, <2", "*". Wybierana jest najwyższa pasująca wersja; axiom.lock ją zapamiętuje.
// Polecenia: axiom publish [--registry DIR] [--dry-run], axiom search [TEKST], axiom add NAZWA[@ZAKRES].
//
// Przy uruchamianiu skryptu z katalogu projektu interpreter czyta axiom.lock (albo axiom.toml) i rejestruje
// pakiety: `import narzedzia` ładuje plik wejściowy pakietu, `import narzedzia.tekst` — src/tekst.ax pakietu.
#include "interp.h"
#include "tools.h"
#include "native.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <algorithm>
#include <cstring>

namespace ax {

namespace fs = std::filesystem;
using namespace nat;

namespace {

std::string u8(const fs::path& p) { auto s = p.generic_u8string(); return std::string(s.begin(), s.end()); }
fs::path P(const std::string& s) { return fs::u8path(s); }
const char* T(const char* pl, const char* en) { return langEnglish() ? en : pl; }

Value dget(const Value& d, const char* key) {
    if (!isKind(d, Kind::Dict)) return Value();
    Value* v = as<DictObj>(d)->find(mkStr(key));
    return v ? *v : Value();
}
std::string sget(const Value& d, const char* key, const std::string& def = "") {
    Value v = dget(d, key);
    return isKind(v, Kind::Str) ? as<StrObj>(v)->s : def;
}
Value ensureTable(const Value& d, const char* key) {
    Value v = dget(d, key);
    if (isKind(v, Kind::Dict)) return v;
    Value t = mkDict();
    as<DictObj>(d)->set(mkStr(key), t);
    return t;
}

// Najbliższy katalog (w górę od start) zawierający axiom.toml; pusty, gdy brak.
std::string findProjectRoot(const std::string& start) {
    std::error_code ec;
    fs::path p = fs::absolute(P(start.empty() ? "." : start), ec);
    if (fs::is_regular_file(p, ec)) p = p.parent_path();
    for (int i = 0; i < 64 && !p.empty(); i++) {
        if (fs::exists(p / "axiom.toml", ec)) return u8(p);
        fs::path up = p.parent_path();
        if (up == p) break;
        p = up;
    }
    return "";
}

Value readToml(Interp& I, const std::string& path) {
    std::string src;
    if (!readAllFile(path, src)) return Value();
    return tomlParseText(I, src);
}

std::string shellQuote(const std::string& s) {
    std::string o = "\"";
    for (char c : s) { if (c == '"') o += "\\\""; else o += c; }
    return o + "\"";
}
int runCmd(const std::string& cmd) {
    std::fflush(stdout);
#ifdef _WIN32
    return std::system(("\"" + cmd + "\"").c_str());   // cmd.exe /c usuwa zewnętrzne cudzysłowy
#else
    return std::system(cmd.c_str());
#endif
}
std::string captureCmd(const std::string& cmd) {
#ifdef _WIN32
    std::FILE* f = _popen(("\"" + cmd + "\"").c_str(), "r");
#else
    std::FILE* f = popen(cmd.c_str(), "r");
#endif
    if (!f) return "";
    std::string out;
    char buf[512];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
#ifdef _WIN32
    _pclose(f);
#else
    pclose(f);
#endif
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    return out;
}
#ifdef _WIN32
const char* kNull = "2>NUL";
#else
const char* kNull = "2>/dev/null";
#endif

// ---------------------------------------------------------------- rejestr i wersje (semver)
struct Ver {
    int64_t p[3] = {0, 0, 0};
    std::string pre;   // 1.0.0-beta: wersja przedpremierowa (niższa niż 1.0.0)
    int parts = 0;
};
bool parseVer(const std::string& s0, Ver& v) {
    std::string s = s0;
    while (!s.empty() && s[0] == 'v') s.erase(0, 1);
    size_t dash = s.find_first_of("-+");
    if (dash != std::string::npos) { if (s[dash] == '-') v.pre = s.substr(dash + 1, s.find('+', dash) - dash - 1); s.resize(dash); }
    size_t pos = 0;
    v.parts = 0;
    while (pos <= s.size() && v.parts < 3) {
        size_t e = s.find('.', pos);
        std::string part = s.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        if (part.empty() || part.find_first_not_of("0123456789") != std::string::npos) return false;
        v.p[v.parts++] = std::stoll(part);
        if (e == std::string::npos) return true;
        pos = e + 1;
    }
    return false;
}
int cmpVer(const Ver& a, const Ver& b) {
    for (int i = 0; i < 3; i++) if (a.p[i] != b.p[i]) return a.p[i] < b.p[i] ? -1 : 1;
    if (a.pre == b.pre) return 0;
    if (a.pre.empty()) return 1;
    if (b.pre.empty()) return -1;
    return a.pre < b.pre ? -1 : 1;
}
std::string trimS(std::string s) {
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace((unsigned char)s[i])) i++;
    return s.substr(i);
}
// czy wersja spełnia zakres ("^1.2", "~1.2.3", ">=1, <2", "=1.0.0", "*")
bool matches(const Ver& v, const std::string& range) {
    std::string r = trimS(range);
    if (r.empty() || r == "*") return v.pre.empty();
    size_t comma = r.find(',');
    if (comma != std::string::npos) return matches(v, r.substr(0, comma)) && matches(v, r.substr(comma + 1));
    std::string op;
    for (const char* o : {">=", "<=", ">", "<", "=", "^", "~"}) if (r.rfind(o, 0) == 0) { op = o; break; }
    Ver b;
    if (!parseVer(trimS(r.substr(op.size())), b)) return false;
    int c = cmpVer(v, b);
    if (op == ">=") return c >= 0;
    if (op == "<=") return c <= 0;
    if (op == ">") return c > 0;
    if (op == "<") return c < 0;
    if (op == "=") return c == 0;
    if (!v.pre.empty() && b.pre.empty()) return false;   // przedpremierowe tylko na wyraźne życzenie
    if (c < 0) return false;
    Ver hi;
    if (op == "~") {   // ~1.2.3 -> <1.3.0 ; ~1 -> <2.0.0
        if (b.parts <= 1) hi.p[0] = b.p[0] + 1;
        else { hi.p[0] = b.p[0]; hi.p[1] = b.p[1] + 1; }
    } else {           // ^ i zakres bez operatora: zgodność wg pierwszego niezerowego składnika
        if (b.p[0] > 0 || b.parts == 1) hi.p[0] = b.p[0] + 1;
        else if (b.p[1] > 0 || b.parts == 2) { hi.p[1] = b.p[1] + 1; }
        else { hi.p[2] = b.p[2] + 1; }
    }
    return cmpVer(v, hi) < 0;
}
bool validRange(const std::string& range) {
    std::string r = trimS(range);
    if (r.empty() || r == "*") return true;
    size_t comma = r.find(',');
    if (comma != std::string::npos) return validRange(r.substr(0, comma)) && validRange(r.substr(comma + 1));
    for (const char* o : {">=", "<=", ">", "<", "=", "^", "~"}) if (r.rfind(o, 0) == 0) { r = trimS(r.substr(std::strlen(o))); break; }
    Ver v;
    return parseVer(r, v);
}

std::string g_registryOverride;   // --registry
fs::path homeDir() {
    const char* h = std::getenv("USERPROFILE");
    if (!h || !*h) h = std::getenv("HOME");
    return h ? P(h) : fs::current_path();
}
fs::path registryDir(Interp& I, const fs::path& root) {
    if (!g_registryOverride.empty()) return fs::absolute(P(g_registryOverride));
    if (!root.empty()) {
        Value cfg = readToml(I, u8(root / "axiom.toml"));
        std::string p = sget(dget(cfg, "registry"), "path");
        if (!p.empty()) { fs::path rp = P(p); return rp.is_relative() ? root / rp : rp; }
    }
    if (const char* e = std::getenv("AXIOM_REGISTRY")) if (*e) return P(e);
    return homeDir() / ".axiom" / "rejestr";
}
// wersje pakietu w rejestrze (rosnąco)
std::vector<std::pair<Ver, std::string>> registryVersions(const fs::path& reg, const std::string& name) {
    std::vector<std::pair<Ver, std::string>> out;
    std::error_code ec;
    fs::path d = reg / P(name);
    if (!fs::is_directory(d, ec)) return out;
    for (auto& e : fs::directory_iterator(d, ec)) {
        if (!e.is_directory(ec)) continue;
        Ver v;
        std::string n = u8(e.path().filename());
        if (parseVer(n, v) && v.parts == 3) out.push_back({v, n});
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return cmpVer(a.first, b.first) < 0; });
    return out;
}
// najwyższa wersja spełniająca zakres; "" gdy brak
std::string registryPick(const fs::path& reg, const std::string& name, const std::string& range) {
    auto vs = registryVersions(reg, name);
    for (auto it = vs.rbegin(); it != vs.rend(); ++it) if (matches(it->first, range)) return it->second;
    return "";
}

struct Resolved {
    std::string name, source, dir, url, rev, commit, version;   // dir: względem katalogu projektu
};

[[noreturn]] void pkgFail(const std::string& msg) { throw std::runtime_error(msg); }

// Pobiera (git) lub lokalizuje (path) zależność i rekurencyjnie jej zależności.
struct Installer {
    Interp& I;
    fs::path root;
    std::map<std::string, Resolved> locked;   // z istniejącego axiom.lock
    std::map<std::string, Resolved> done;
    std::vector<std::string> order;
    bool verbose = true;

    std::string relToRoot(const fs::path& p) {
        std::error_code ec;
        fs::path r = fs::relative(p, root, ec);
        return ec || r.empty() ? u8(p) : u8(r);
    }

    void resolveAll(const Value& deps, const fs::path& base, const std::string& parent) {
        if (!isKind(deps, Kind::Dict)) return;
        std::vector<std::pair<std::string, Value>> items;
        as<DictObj>(deps)->each([&](const Value& k, const Value& v) { items.push_back({as<StrObj>(k)->s, v}); });
        for (auto& [name, spec] : items) resolveOne(name, spec, base, parent);
    }

    void resolveOne(const std::string& name, const Value& spec, const fs::path& base, const std::string& parent) {
        Resolved r;
        r.name = name;
        std::string path = sget(spec, "path"), git = sget(spec, "git");
        std::string range = isKind(spec, Kind::Str) ? as<StrObj>(spec)->s : sget(spec, "version");
        std::error_code ec;
        fs::path dir;
        if (path.empty() && git.empty()) {   // rejestr
            if (!validRange(range)) pkgFail(std::string(T("zależność '", "dependency '")) + name + "': " + T("niepoprawny zakres wersji '", "invalid version range '") + range + "'");
            fs::path reg = sget(spec, "registry").empty() ? registryDir(I, root) : P(sget(spec, "registry"));
            r.source = "registry";
            r.rev = range.empty() ? "*" : range;
            auto lk = locked.find(name);
            std::string ver;
            Ver lv;
            if (lk != locked.end() && lk->second.source == "registry" && parseVer(lk->second.version, lv) && matches(lv, r.rev) &&
                fs::is_directory(reg / P(name) / P(lk->second.version), ec))
                ver = lk->second.version;   // wersja z axiom.lock, dopóki spełnia zakres
            if (ver.empty()) ver = registryPick(reg, name, r.rev);
            if (ver.empty()) {
                auto vs = registryVersions(reg, name);
                std::string have;
                for (auto& v : vs) have += (have.empty() ? "" : ", ") + v.second;
                pkgFail(std::string(T("pakiet '", "package '")) + name + "' " + r.rev + ": " +
                        (vs.empty() ? std::string(T("nie ma go w rejestrze ", "not found in registry ")) + u8(reg)
                                    : std::string(T("brak pasującej wersji (dostępne: ", "no matching version (available: ")) + have + ")"));
            }
            dir = reg / P(name) / P(ver);
            r.url = u8(reg);
        } else if (!path.empty()) {
            r.source = "path";
            dir = fs::weakly_canonical(base / P(path), ec);
            if (!fs::is_directory(dir, ec)) pkgFail(std::string(T("zależność '", "dependency '")) + name + "': " + T("nie ma katalogu ", "no directory ") + u8(dir));
        } else if (!git.empty()) {
            r.source = "git";
            r.url = git;
            r.rev = sget(spec, "tag", sget(spec, "branch", sget(spec, "rev")));
            dir = root / ".axiom" / "pakiety" / P(name);
            auto lk = locked.find(name);
            std::string want = lk != locked.end() && lk->second.url == git && lk->second.rev == r.rev ? lk->second.commit : "";
            if (!fs::exists(dir / ".git", ec)) {
                fs::create_directories(dir.parent_path(), ec);
                if (verbose) std::printf("%s %s (%s%s%s)\n", T("Pobieranie", "Fetching"), name.c_str(), git.c_str(), r.rev.empty() ? "" : " @ ", r.rev.c_str());
                std::string cmd = "git -c advice.detachedHead=false clone --quiet ";
                if (want.empty() && !r.rev.empty() && dget(spec, "rev").isNone()) cmd += "--depth 1 --branch " + shellQuote(r.rev) + " ";
                cmd += shellQuote(git) + " " + shellQuote(u8(dir));
                if (runCmd(cmd) != 0) pkgFail(std::string(T("nie udało się pobrać pakietu '", "failed to fetch package '")) + name + "' (git clone " + git + ")");
                std::string target = !want.empty() ? want : (!dget(spec, "rev").isNone() ? r.rev : "");
                if (!target.empty() && runCmd("git -c advice.detachedHead=false -C " + shellQuote(u8(dir)) + " checkout --quiet " + shellQuote(target)) != 0)
                    pkgFail(std::string(T("pakiet '", "package '")) + name + "': " + T("nie można przełączyć na ", "cannot check out ") + target);
            }
            r.commit = captureCmd("git -C " + shellQuote(u8(dir)) + " rev-parse HEAD " + kNull);
        } else {
            pkgFail(std::string(T("zależność '", "dependency '")) + name + T("': brak 'path' ani 'git'", "': neither 'path' nor 'git' given"));
        }
        r.dir = relToRoot(dir);
        auto prev = done.find(name);
        if (prev != done.end()) {
            if (prev->second.dir != r.dir)
                std::fprintf(stderr, "%s '%s' %s (%s, %s) — %s %s\n", T("uwaga: pakiet", "warning: package"), name.c_str(),
                             T("wymagany z dwóch źródeł", "required from two sources"), prev->second.dir.c_str(), r.dir.c_str(),
                             T("używam", "using"), prev->second.dir.c_str());
            return;
        }
        Value meta = readToml(I, u8(dir / "axiom.toml"));
        r.version = sget(dget(meta, "package"), "version");
        if (r.source == "registry") r.dir = u8(dir);   // bezwzględnie: rejestr leży poza projektem
        done[name] = r;
        order.push_back(name);
        if (verbose) std::printf("  %s %s%s%s  [%s]%s%s\n", name.c_str(), r.version.empty() ? "" : "v", r.version.c_str(), "",
                                 r.source.c_str(), parent.empty() ? "" : T("  (zależność pakietu ", "  (dependency of "),
                                 parent.empty() ? "" : (parent + ")").c_str());
        resolveAll(dget(meta, "dependencies"), dir, name);
    }
};

std::map<std::string, Resolved> readLock(Interp& I, const fs::path& root) {
    std::map<std::string, Resolved> out;
    Value lk = readToml(I, u8(root / "axiom.lock"));
    Value arr = dget(lk, "package");
    if (!isKind(arr, Kind::List)) return out;
    for (auto& e : as<ListObj>(arr)->items) {
        Resolved r;
        r.name = sget(e, "name"); r.source = sget(e, "source"); r.dir = sget(e, "dir"); r.url = sget(e, "git");
        if (r.url.empty()) r.url = sget(e, "registry");
        r.rev = sget(e, "rev"); r.commit = sget(e, "commit"); r.version = sget(e, "version");
        if (!r.name.empty()) out[r.name] = r;
    }
    return out;
}

void writeLock(const fs::path& root, const Installer& ins) {
    std::string s = "# Plik generowany przez `axiom install` — nie edytuj ręcznie.\n";
    for (auto& name : ins.order) {
        const Resolved& r = ins.done.at(name);
        auto q = [](const std::string& v) {
            std::string o = "\"";
            for (char c : v) { if (c == '"' || c == '\\') o += '\\'; o += c; }
            return o + "\"";
        };
        s += "\n[[package]]\nname = " + q(r.name) + "\nsource = " + q(r.source) + "\ndir = " + q(r.dir) + "\n";
        if (!r.version.empty()) s += "version = " + q(r.version) + "\n";
        if (!r.url.empty()) s += (r.source == "registry" ? "registry = " : "git = ") + q(r.url) + "\n";
        if (!r.rev.empty()) s += "rev = " + q(r.rev) + "\n";
        if (!r.commit.empty()) s += "commit = " + q(r.commit) + "\n";
    }
    writeAllFile(u8(root / "axiom.lock"), s);
}

int doInstall(Interp& I, const fs::path& root, bool update) {
    Value cfg = readToml(I, u8(root / "axiom.toml"));
    if (cfg.isNone()) { std::fprintf(stderr, "axiom: %s %s\n", T("nie można odczytać", "cannot read"), u8(root / "axiom.toml").c_str()); return 1; }
    Installer ins{I, root};
    if (!update) ins.locked = readLock(I, root);
    ins.resolveAll(dget(cfg, "dependencies"), root, "");
    Value dev = dget(cfg, "dev-dependencies");
    ins.resolveAll(dev, root, "");
    writeLock(root, ins);
    std::printf("%s: %zu %s\n", T("Gotowe", "Done"), ins.order.size(), T("pakiet(y) w axiom.lock", "package(s) in axiom.lock"));
    return 0;
}

// Edycja axiom.toml w miejscu (zachowuje komentarze i układ): ustawia / usuwa wpis `nazwa = { ... }` w sekcji.
std::string tomlQuote(const std::string& v) {
    std::string o = "\"";
    for (char c : v) { if (c == '"' || c == '\\') o += '\\'; o += c; }
    return o + "\"";
}
bool editDependency(std::string& text, const std::string& section, const std::string& name, const std::string* inlineValue) {
    std::vector<std::string> lines;
    size_t st = 0;
    while (st <= text.size()) {
        size_t e = text.find('\n', st);
        if (e == std::string::npos) { if (st < text.size()) lines.push_back(text.substr(st)); break; }
        lines.push_back(text.substr(st, e - st));
        st = e + 1;
    }
    auto trimS = [](std::string s) {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
        size_t b = s.find_first_not_of(" \t");
        return b == std::string::npos ? std::string() : s.substr(b);
    };
    auto keyOf = [&](const std::string& ln) {
        std::string t = trimS(ln);
        size_t eq = t.find('=');
        if (eq == std::string::npos || t.empty() || t[0] == '#' || t[0] == '[') return std::string();
        std::string k = trimS(t.substr(0, eq));
        if (k.size() >= 2 && k.front() == '"' && k.back() == '"') k = k.substr(1, k.size() - 2);
        return k;
    };
    bool changed = false;
    // forma tabeli: [dependencies.nazwa] ... do następnego nagłówka
    std::string tableHdr = "[" + section + "." + name + "]";
    for (size_t i = 0; i < lines.size(); i++) {
        if (trimS(lines[i]) != tableHdr) continue;
        size_t j = i + 1;
        while (j < lines.size() && trimS(lines[j]).rfind("[", 0) != 0) j++;
        lines.erase(lines.begin() + (std::ptrdiff_t)i, lines.begin() + (std::ptrdiff_t)j);
        changed = true;
        break;
    }
    size_t hdr = lines.size();
    for (size_t i = 0; i < lines.size(); i++) if (trimS(lines[i]) == "[" + section + "]") { hdr = i; break; }
    if (hdr == lines.size()) {
        if (!inlineValue) { text.clear(); for (auto& l : lines) text += l + "\n"; return changed; }
        if (!lines.empty() && !trimS(lines.back()).empty()) lines.push_back("");
        lines.push_back("[" + section + "]");
        hdr = lines.size() - 1;
    }
    size_t end = hdr + 1;
    while (end < lines.size() && trimS(lines[end]).rfind("[", 0) != 0) end++;
    size_t found = lines.size(), lastEntry = hdr;
    for (size_t i = hdr + 1; i < end; i++) {
        std::string k = keyOf(lines[i]);
        if (!k.empty()) lastEntry = i;
        if (k == name) found = i;
    }
    std::string entry = inlineValue ? name + " = " + *inlineValue : "";
    if (found != lines.size()) {
        if (inlineValue) lines[found] = entry;
        else lines.erase(lines.begin() + (std::ptrdiff_t)found);
        changed = true;
    } else if (inlineValue) {
        lines.insert(lines.begin() + (std::ptrdiff_t)(lastEntry + 1), entry);
        changed = true;
    }
    text.clear();
    for (auto& l : lines) text += l + "\n";
    return changed;
}

std::string defaultName(const fs::path& dir) {
    std::string n = u8(dir.filename());
    for (auto& c : n) if (!(std::isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 128)) c = '_';
    return n.empty() ? "projekt" : n;
}

int doInit(const fs::path& dir, const std::string& nameArg) {
    std::error_code ec;
    if (fs::exists(dir / "axiom.toml", ec)) { std::fprintf(stderr, "axiom: %s %s\n", u8(dir / "axiom.toml").c_str(), T("już istnieje", "already exists")); return 1; }
    std::string name = nameArg.empty() ? defaultName(dir) : nameArg;
    fs::create_directories(dir / "src", ec);
    fs::create_directories(dir / "tests", ec);
    writeAllFile(u8(dir / "axiom.toml"),
                 "[package]\nname = \"" + name + "\"\nversion = \"0.1.0\"\ndescription = \"\"\nmain = \"src/main.ax\"\n\n"
                 "[dependencies]\n# narzedzia = { path = \"../narzedzia\" }\n# json5 = { git = \"https://github.com/uzytkownik/json5-ax\", tag = \"v1.0\" }\n");
    if (!fs::exists(dir / "src" / "main.ax", ec))
        writeAllFile(u8(dir / "src" / "main.ax"), "## Punkt wejścia programu.\nfun main() {\n    print(\"Witaj z projektu " + name + "!\");\n}\n");
    if (!fs::exists(dir / "tests" / "test_main.ax", ec))
        writeAllFile(u8(dir / "tests" / "test_main.ax"), "test \"dodawanie\" {\n    assert(1 + 1 == 2);\n}\n");
    if (!fs::exists(dir / ".gitignore", ec)) writeAllFile(u8(dir / ".gitignore"), ".axiom/\n*.exe\n*.axc\n");
    std::printf("%s '%s' %s %s\n", T("Utworzono projekt", "Created project"), name.c_str(), T("w", "in"), u8(dir).c_str());
    std::printf("  axiom run        %s\n  axiom test       %s\n  axiom add NAZWA --path DIR | --git URL [--tag T]\n",
                T("uruchom src/main.ax", "run src/main.ax"), T("uruchom testy z katalogu tests", "run tests from the tests directory"));
    return 0;
}

} // namespace

// Rejestruje pakiety projektu, w którym leży `start` (plik lub katalog). Zwraca katalog projektu albo "".
std::string setupProject(Interp& I, const std::string& start) {
    std::string rootS = findProjectRoot(start);
    if (rootS.empty()) return "";
    fs::path root = P(rootS);
    std::error_code ec;
    if (fs::is_directory(root / "src", ec)) I.searchPaths.insert(I.searchPaths.begin(), u8(root / "src"));
    std::map<std::string, Resolved> pk;
    try {
        pk = readLock(I, root);
        if (pk.empty()) {   // brak axiom.lock: zależności lokalne wprost z axiom.toml
            Value cfg = readToml(I, u8(root / "axiom.toml"));
            Value deps = dget(cfg, "dependencies");
            if (isKind(deps, Kind::Dict)) as<DictObj>(deps)->each([&](const Value& k, const Value& v) {
                std::string name = as<StrObj>(k)->s, path = sget(v, "path");
                Resolved r; r.name = name;
                r.dir = !path.empty() ? path : u8(fs::path(".axiom") / "pakiety" / P(name));
                if (path.empty() && sget(v, "git").empty()) {   // rejestr: najwyższa pasująca wersja
                    fs::path reg = sget(v, "registry").empty() ? registryDir(I, root) : P(sget(v, "registry"));
                    std::string range = isKind(v, Kind::Str) ? as<StrObj>(v)->s : sget(v, "version");
                    std::string ver = registryPick(reg, name, range);
                    r.dir = u8(reg / P(name) / P(ver.empty() ? "?" : ver));
                }
                pk[name] = r;
            });
        }
    } catch (AxThrow&) {
        std::fprintf(stderr, "axiom: %s %s\n", T("błąd w pliku", "error in file"), u8(root / "axiom.toml").c_str());
        return rootS;
    }
    for (auto& [name, r] : pk) {
        fs::path dir = P(r.dir);
        if (dir.is_relative()) dir = root / dir;
        if (!fs::is_directory(dir, ec)) {
            std::fprintf(stderr, "%s '%s' %s (%s) — %s\n", T("uwaga: pakietu", "warning: package"), name.c_str(),
                         T("nie zainstalowano", "is not installed"), u8(dir).c_str(), T("uruchom: axiom install", "run: axiom install"));
            continue;
        }
        Value meta = readToml(I, u8(dir / "axiom.toml"));
        std::string lib = sget(dget(meta, "package"), "lib");
        fs::path src = fs::is_directory(dir / "src", ec) ? dir / "src" : dir;
        std::vector<fs::path> cands;
        if (!lib.empty()) cands.push_back(dir / P(lib));
        for (fs::path c : {src / "lib.ax", src / P(name + ".ax"), src / "module.ax", dir / P(name + ".ax"), dir / "module.ax", dir / "lib.ax"}) cands.push_back(c);
        std::string entry;
        for (auto& c : cands) if (fs::is_regular_file(c, ec)) { entry = u8(c); break; }
        I.packages[name] = {entry, u8(src)};
    }
    return rootS;
}

// Plik main projektu (do `axiom run` bez argumentów); "" gdy brak projektu.
std::string projectMain(Interp& I, const std::string& root) {
    Value cfg = readToml(I, u8(P(root) / "axiom.toml"));
    std::string m = sget(dget(cfg, "package"), "main", "src/main.ax");
    return u8(P(root) / P(m));
}

int toolPkg(Interp& I, const std::string& cmd, const std::vector<std::string>& argsIn) {
    std::error_code ec;
    std::vector<std::string> args = argsIn;
    try {
        if (cmd == "new") {
            if (args.empty()) { std::fprintf(stderr, "%s\n", T("użycie: axiom new NAZWA", "usage: axiom new NAME")); return 2; }
            fs::path dir = P(args[0]);
            if (fs::exists(dir, ec) && !fs::is_empty(dir, ec)) { std::fprintf(stderr, "axiom: %s '%s' %s\n", T("katalog", "directory"), args[0].c_str(), T("już istnieje i nie jest pusty", "already exists and is not empty")); return 1; }
            return doInit(fs::absolute(dir, ec), defaultName(dir));
        }
        if (cmd == "init") return doInit(fs::current_path(ec), args.empty() ? "" : args[0]);
        // --registry KATALOG (dla publish / search / add / install)
        std::vector<std::string> args2;
        bool dryRun = false;
        for (size_t i = 0; i < args.size(); i++) {
            if (args[i] == "--registry") { if (i + 1 >= args.size()) pkgFail("--registry: brak wartości"); g_registryOverride = args[++i]; }
            else if (args[i] == "--dry-run") dryRun = true;
            else args2.push_back(args[i]);
        }
        args = args2;
        if (cmd == "search") {
            std::string rs = findProjectRoot(".");
            fs::path reg = registryDir(I, rs.empty() ? fs::path() : P(rs));
            std::string q = args.empty() ? "" : args[0];
            for (auto& c : q) c = (char)std::tolower((unsigned char)c);
            std::vector<std::string> names;
            if (fs::is_directory(reg, ec))
                for (auto& e : fs::directory_iterator(reg, ec)) if (e.is_directory(ec)) names.push_back(u8(e.path().filename()));
            std::sort(names.begin(), names.end());
            int shown = 0;
            for (auto& n : names) {
                auto vs = registryVersions(reg, n);
                if (vs.empty()) continue;
                Value meta = readToml(I, u8(reg / P(n) / P(vs.back().second) / "axiom.toml"));
                std::string desc = sget(dget(meta, "package"), "description");
                std::string hay = n + " " + desc;
                for (auto& c : hay) c = (char)std::tolower((unsigned char)c);
                if (!q.empty() && hay.find(q) == std::string::npos) continue;
                std::printf("%-20s %-10s %s\n", n.c_str(), vs.back().second.c_str(), desc.c_str());
                shown++;
            }
            if (!shown) std::printf("%s %s\n", T("Brak pakietów w rejestrze", "No packages in registry"), u8(reg).c_str());
            return 0;
        }
        std::string rootS = findProjectRoot(".");
        if (rootS.empty()) { std::fprintf(stderr, "axiom %s: %s\n", cmd.c_str(), T("nie znaleziono axiom.toml (utwórz projekt: axiom init)", "axiom.toml not found (create a project: axiom init)")); return 1; }
        fs::path root = P(rootS);
        std::string tomlPath = u8(root / "axiom.toml");
        if (cmd == "install") return doInstall(I, root, false);
        if (cmd == "publish") {
            Value cfg = readToml(I, tomlPath);
            Value pkg = dget(cfg, "package");
            std::string name = sget(pkg, "name"), version = sget(pkg, "version");
            Ver v;
            if (name.empty()) pkgFail(T("axiom.toml: brak [package] name", "axiom.toml: missing [package] name"));
            if (!parseVer(version, v) || v.parts != 3) pkgFail(std::string(T("axiom.toml: wersja musi mieć postać X.Y.Z (jest '", "axiom.toml: version must be X.Y.Z (found '")) + version + "')");
            // zależności lokalne (path) nie są przenośne: pakiet w rejestrze może zależeć tylko od rejestru i git
            Value deps = dget(cfg, "dependencies");
            if (isKind(deps, Kind::Dict)) as<DictObj>(deps)->each([&](const Value& k, const Value& d) {
                if (!sget(d, "path").empty()) pkgFail(std::string(T("zależność '", "dependency '")) + as<StrObj>(k)->s +
                                                      T("' wskazuje katalog lokalny (path) — opublikuj ją najpierw i użyj zakresu wersji",
                                                        "' points to a local directory (path) — publish it first and use a version range"));
            });
            fs::path reg = registryDir(I, root);
            fs::path dest = reg / P(name) / P(version);
            if (fs::exists(dest, ec)) pkgFail(std::string(T("wersja ", "version ")) + version + T(" pakietu '", " of package '") + name + T("' już jest w rejestrze (wersje są niezmienne — podnieś version)", "' is already in the registry (versions are immutable — bump version)"));
            // pliki pakietu: wszystko poza .git, .axiom, axiom.lock i plikami wykonywalnymi
            std::vector<fs::path> files;
            for (auto it = fs::recursive_directory_iterator(root, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
                std::string top = u8(fs::relative(it->path(), root, ec));
                std::string first = top.substr(0, top.find('/'));
                if (first == ".git" || first == ".axiom" || first == "axiom.lock" || first == "target") { if (it->is_directory(ec)) it.disable_recursion_pending(); continue; }
                std::string ext = u8(it->path().extension());
                if (it->is_regular_file(ec) && ext != ".exe" && ext != ".axc" && ext != ".dll" && ext != ".so") files.push_back(it->path());
            }
            std::printf("%s %s %s -> %s\n", dryRun ? T("Sprawdzono", "Checked") : T("Publikowanie", "Publishing"), name.c_str(), version.c_str(), u8(dest).c_str());
            for (auto& f : files) std::printf("  %s\n", u8(fs::relative(f, root, ec)).c_str());
            if (dryRun) return 0;
            fs::path tmp = reg / P(name) / P("." + version + ".tmp");
            fs::remove_all(tmp, ec);
            for (auto& f : files) {
                fs::path to = tmp / fs::relative(f, root, ec);
                fs::create_directories(to.parent_path(), ec);
                fs::copy_file(f, to, fs::copy_options::overwrite_existing, ec);
                if (ec) pkgFail(std::string(T("nie można skopiować ", "cannot copy ")) + u8(f) + ": " + ec.message());
            }
            fs::rename(tmp, dest, ec);   // atomowo: wersja pojawia się w całości albo wcale
            if (ec) pkgFail(std::string(T("nie można zapisać w rejestrze: ", "cannot write to registry: ")) + ec.message());
            std::printf("%s: %zu %s\n", T("Opublikowano", "Published"), files.size(), T("plik(ów)", "file(s)"));
            return 0;
        }
        if (cmd == "update") {
            if (!args.empty()) {   // aktualizacja wybranych pakietów git: usunięcie kopii i wpisu blokady
                for (auto& n : args) fs::remove_all(root / ".axiom" / "pakiety" / P(n), ec);
                Installer tmp{I, root};
                tmp.locked = readLock(I, root);
                for (auto& n : args) tmp.locked.erase(n);
                Value cfg = readToml(I, tomlPath);
                tmp.resolveAll(dget(cfg, "dependencies"), root, "");
                tmp.resolveAll(dget(cfg, "dev-dependencies"), root, "");
                writeLock(root, tmp);
                return 0;
            }
            fs::remove_all(root / ".axiom" / "pakiety", ec);
            return doInstall(I, root, true);
        }
        if (cmd == "deps") {
            auto pk = readLock(I, root);
            if (pk.empty()) { std::printf("%s\n", T("Brak zainstalowanych pakietów (axiom install).", "No installed packages (axiom install).")); return 0; }
            for (auto& [n, r] : pk)
                std::printf("%-20s %-10s %-5s %s%s%s\n", n.c_str(), r.version.c_str(), r.source.c_str(), r.source == "git" ? r.url.c_str() : r.dir.c_str(),
                            r.commit.empty() ? "" : " @ ", r.commit.substr(0, 10).c_str());
            return 0;
        }
        if (cmd == "add" || cmd == "remove") {
            if (args.empty()) { std::fprintf(stderr, "%s\n", cmd == "add" ? T("użycie: axiom add NAZWA (--path KATALOG | --git URL [--tag T | --branch B | --rev R]) [--dev]", "usage: axiom add NAME (--path DIR | --git URL [--tag T | --branch B | --rev R]) [--dev]") : T("użycie: axiom remove NAZWA", "usage: axiom remove NAME")); return 2; }
            std::string text;
            if (!readAllFile(tomlPath, text)) pkgFail(T("nie można odczytać axiom.toml", "cannot read axiom.toml"));
            readToml(I, tomlPath);   // sprawdzenie poprawności przed edycją
            std::string name = args[0];
            bool dev = false;
            std::vector<std::pair<std::string, std::string>> spec;
            for (size_t i = 1; i < args.size(); i++) {
                const std::string& a = args[i];
                auto val = [&]() -> std::string { if (i + 1 >= args.size()) pkgFail(a + T(": brak wartości", ": missing value")); return args[++i]; };
                if (a == "--dev") dev = true;
                else if (a == "--path" || a == "--git" || a == "--tag" || a == "--branch" || a == "--rev") spec.push_back({a.substr(2), val()});
                else pkgFail(T("nieznana opcja: ", "unknown option: ") + a);
            }
            std::string section = dev ? "dev-dependencies" : "dependencies";
            if (cmd == "remove") {
                bool removed = editDependency(text, section, name, nullptr);
                if (!removed && !dev) removed = editDependency(text, "dev-dependencies", name, nullptr);
                if (!removed) { std::fprintf(stderr, "axiom: %s '%s'\n", T("brak zależności", "no dependency"), name.c_str()); return 1; }
                fs::remove_all(root / ".axiom" / "pakiety" / P(name), ec);
            } else {
                bool hasSrc = false;
                for (auto& kv : spec) if (kv.first == "path" || kv.first == "git") hasSrc = true;
                std::string v;
                if (!hasSrc) {   // z rejestru: axiom add nazwa  /  axiom add nazwa@^1.2
                    std::string range;
                    size_t at = name.find('@');
                    if (at != std::string::npos) { range = name.substr(at + 1); name.resize(at); }
                    fs::path reg = registryDir(I, root);
                    if (range.empty()) {
                        auto vs = registryVersions(reg, name);
                        if (vs.empty()) pkgFail(std::string(T("pakietu '", "package '")) + name + T("' nie ma w rejestrze ", "' is not in registry ") + u8(reg) +
                                                T(" (zależność lokalna: --path KATALOG, z repozytorium: --git URL)", " (local dependency: --path DIR, repository: --git URL)"));
                        range = "^" + vs.back().second;
                    } else if (!validRange(range)) pkgFail(std::string(T("niepoprawny zakres wersji '", "invalid version range '")) + range + "'");
                    if (registryPick(reg, name, range).empty()) {   // sprawdzenie przed zmianą axiom.toml
                        std::string have;
                        for (auto& x : registryVersions(reg, name)) have += (have.empty() ? "" : ", ") + x.second;
                        pkgFail(std::string(T("pakiet '", "package '")) + name + "' " + range + ": " +
                                (have.empty() ? std::string(T("nie ma go w rejestrze ", "not found in registry ")) + u8(reg)
                                              : std::string(T("brak pasującej wersji (dostępne: ", "no matching version (available: ")) + have + ")"));
                    }
                    v = tomlQuote(range);
                } else {
                    v = "{ ";
                    for (size_t k = 0; k < spec.size(); k++) v += (k ? ", " : "") + spec[k].first + " = " + tomlQuote(spec[k].second);
                    v += " }";
                }
                editDependency(text, section, name, &v);
            }
            writeAllFile(tomlPath, text);
            std::printf("%s %s %s axiom.toml\n", cmd == "add" ? T("Dodano", "Added") : T("Usunięto", "Removed"), name.c_str(), cmd == "add" ? T("do", "to") : T("z", "from"));
            return doInstall(I, root, false);
        }
    } catch (std::runtime_error& e) {
        std::fprintf(stderr, "axiom %s: %s\n", cmd.c_str(), e.what());
        return 1;
    } catch (AxThrow& e) {
        std::fprintf(stderr, "axiom %s: %s\n", cmd.c_str(), I.formatException(e.exc).c_str());
        return 1;
    }
    return 2;
}

} // namespace ax
