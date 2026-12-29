// Axiom — menedżer pakietów (axpm): projekty z plikiem axiom.toml, zależności lokalne (path) i z repozytoriów git,
// plik blokady axiom.lock, katalog .axiom/pakiety. Polecenia: axiom new / init / add / remove / install / update / deps.
//
//   [package]                       [dependencies]
//   name = "demo"                   narzedzia = { path = "../narzedzia" }
//   version = "0.1.0"               json5 = { git = "https://github.com/x/json5-ax", tag = "v1.2" }
//   main = "src/main.ax"
//
// Przy uruchamianiu skryptu z katalogu projektu interpreter czyta axiom.lock (albo axiom.toml) i rejestruje
// pakiety: `import narzedzia` ładuje plik wejściowy pakietu, `import narzedzia.tekst` — src/tekst.ax pakietu.
#include "interp.h"
#include "tools.h"
#include "native.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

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

// Uruchamia git bez powłoki: argumenty (adresy i nazwy z cudzych axiom.toml) trafiają do programu dosłownie.
// out: przechwycone wyjście (błędy są wtedy pomijane). Wynik: kod wyjścia, -1 = nie udało się uruchomić.
#ifdef _WIN32
std::wstring wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
std::wstring winQuote(const std::wstring& a) {           // odwrotność CommandLineToArgvW
    std::wstring o = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { slashes++; continue; }
        o.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        slashes = 0;
        o += c;
    }
    o.append(2 * slashes, L'\\');
    return o + L"\"";
}
// Tylko z PATH: CreateProcess szukałby najpierw w bieżącym katalogu, czyli w cudzym projekcie.
std::wstring findGit() {
    const DWORD n = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    std::wstring path(n, L'\0');
    if (n) path.resize(GetEnvironmentVariableW(L"PATH", &path[0], n));
    for (size_t i = 0; i <= path.size();) {
        size_t e = std::min(path.find(L';', i), path.size());
        std::wstring dir = path.substr(i, e - i);
        i = e + 1;
        if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"') dir = dir.substr(1, dir.size() - 2);
        if (!fs::path(dir).is_absolute()) continue;
        std::error_code ec;
        const fs::path exe = fs::path(dir) / L"git.exe";
        if (fs::is_regular_file(exe, ec)) return exe.wstring();
    }
    return L"";
}
int runGit(const std::vector<std::string>& args, std::string* out = nullptr) {
    std::fflush(stdout);
    const std::wstring exe = findGit();
    if (exe.empty()) return -1;
    std::wstring cmd = winQuote(exe);
    for (auto& a : args) cmd += L" " + winQuote(wide(a));
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr, nul = INVALID_HANDLE_VALUE;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (out) {
        if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nul; si.hStdOutput = wr; si.hStdError = nul;
    }
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    if (wr) CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (ok && out) {
        char buf[512];
        DWORD got = 0;
        while (ReadFile(rd, buf, sizeof buf, &got, nullptr) && got) out->append(buf, got);
    }
    if (rd) CloseHandle(rd);
    if (!ok) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}
#else
int runGit(const std::vector<std::string>& args, std::string* out = nullptr) {
    std::fflush(stdout);
    std::vector<char*> argv{const_cast<char*>("git")};
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    int fd[2] = {-1, -1};
    if (out && pipe(fd) != 0) return -1;
    const pid_t pid = fork();
    if (pid < 0) { if (out) { close(fd[0]); close(fd[1]); } return -1; }
    if (pid == 0) {
        if (out) {
            dup2(fd[1], 1);
            const int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) dup2(nul, 2);
            close(fd[0]);
            close(fd[1]);
        }
        execvp("git", argv.data());
        _exit(127);
    }
    if (out) {
        close(fd[1]);
        char buf[512];
        for (;;) {
            const ssize_t n = read(fd[0], buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            out->append(buf, (size_t)n);
        }
        close(fd[0]);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return !WIFEXITED(st) ? 1 : WEXITSTATUS(st) == 127 ? -1 : WEXITSTATUS(st);
}
#endif

// Nazwa pakietu jest też nazwą jego katalogu w .axiom/pakiety: litery, cyfry, _, - i kropka w środku.
bool validName(const std::string& n) {
    if (n.empty() || n.front() == '.' || n.front() == '-' || n.back() == '.') return false;
    for (unsigned char c : n) if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.' || c >= 128)) return false;
    return true;
}

struct Resolved {
    std::string name, source, dir, url, rev, commit, version;   // dir: względem katalogu projektu
};

[[noreturn]] void pkgFail(const std::string& msg) { throw std::runtime_error(msg); }

void needName(const std::string& n) {
    if (!validName(n)) pkgFail(std::string(T("niedozwolona nazwa pakietu '", "invalid package name '")) + n + "'" +
                               T(" (litery, cyfry, '_', '-' i '.' w środku)", " (letters, digits, '_', '-' and inner '.')"));
}
// Wartość zaczynająca się od '-' byłaby dla gita opcją.
void needGitValue(const std::string& name, const std::string& v) {
    if (!v.empty() && v.front() == '-') pkgFail(std::string(T("zależność '", "dependency '")) + name + T("': niedozwolona wartość '", "': invalid value '") + v + "'");
}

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
        needName(name);
        Resolved r;
        r.name = name;
        std::string path = sget(spec, "path"), git = sget(spec, "git");
        if (isKind(spec, Kind::Str)) pkgFail(std::string(T("zależność '", "dependency '")) + name +
                                             T("': podaj { path = \"...\" } albo { git = \"...\" } (rejestr pakietów nie jest jeszcze dostępny)",
                                               "': use { path = \"...\" } or { git = \"...\" } (a package registry is not available yet)"));
        std::error_code ec;
        fs::path dir;
        if (!path.empty()) {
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
            for (auto& v : {git, r.rev, want}) needGitValue(name, v);
            if (!fs::exists(dir / ".git", ec)) {
                fs::create_directories(dir.parent_path(), ec);
                if (verbose) std::printf("%s %s (%s%s%s)\n", T("Pobieranie", "Fetching"), name.c_str(), git.c_str(), r.rev.empty() ? "" : " @ ", r.rev.c_str());
                std::vector<std::string> cmd = {"-c", "advice.detachedHead=false", "-c", "protocol.ext.allow=never", "clone", "--quiet"};
                if (want.empty() && !r.rev.empty() && dget(spec, "rev").isNone()) cmd.insert(cmd.end(), {"--depth", "1", "--branch", r.rev});
                cmd.insert(cmd.end(), {"--", git, u8(dir)});
                const int rc = runGit(cmd);
                if (rc == -1) pkgFail(T("nie znaleziono programu git", "the git program was not found"));
                if (rc != 0) pkgFail(std::string(T("nie udało się pobrać pakietu '", "failed to fetch package '")) + name + "' (git clone " + git + ")");
                std::string target = !want.empty() ? want : (!dget(spec, "rev").isNone() ? r.rev : "");
                if (!target.empty() && runGit({"-c", "advice.detachedHead=false", "-C", u8(dir), "checkout", "--quiet", target, "--"}) != 0)
                    pkgFail(std::string(T("pakiet '", "package '")) + name + "': " + T("nie można przełączyć na ", "cannot check out ") + target);
            }
            runGit({"-C", u8(dir), "rev-parse", "HEAD"}, &r.commit);
            while (!r.commit.empty() && std::isspace((unsigned char)r.commit.back())) r.commit.pop_back();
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
        r.rev = sget(e, "rev"); r.commit = sget(e, "commit"); r.version = sget(e, "version");
        if (!r.name.empty()) out[r.name] = r;
    }
    return out;
}

void writeLock(const fs::path& root, const Installer& ins) {
    std::string s = T("# Plik generowany przez `axiom install` — nie edytuj ręcznie.\n", "# Generated by `axiom install` — do not edit.\n");
    for (auto& name : ins.order) {
        const Resolved& r = ins.done.at(name);
        auto q = [](const std::string& v) {
            std::string o = "\"";
            for (char c : v) { if (c == '"' || c == '\\') o += '\\'; o += c; }
            return o + "\"";
        };
        s += "\n[[package]]\nname = " + q(r.name) + "\nsource = " + q(r.source) + "\ndir = " + q(r.dir) + "\n";
        if (!r.version.empty()) s += "version = " + q(r.version) + "\n";
        if (!r.url.empty()) s += "git = " + q(r.url) + "\n";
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
                 "[dependencies]\n# mylib = { path = \"../mylib\" }\n# json5 = { git = \"https://github.com/user/json5-ax\", tag = \"v1.0\" }\n");
    if (!fs::exists(dir / "src" / "main.ax", ec))
        writeAllFile(u8(dir / "src" / "main.ax"), std::string(T("## Punkt wejścia programu.\nfun main() {\n    print(\"Witaj z projektu ", "## Program entry point.\nfun main() {\n    print(\"Hello from ")) + name + "!\");\n}\n");
    if (!fs::exists(dir / "tests" / "test_main.ax", ec))
        writeAllFile(u8(dir / "tests" / "test_main.ax"), std::string(T("test \"dodawanie\"", "test \"addition\"")) + " {\n    assert(1 + 1 == 2);\n}\n");
    if (!fs::exists(dir / ".gitignore", ec)) writeAllFile(u8(dir / ".gitignore"), ".axiom/\n*.exe\n*.axc\n");
    std::printf("%s '%s' %s %s\n", T("Utworzono projekt", "Created project"), name.c_str(), T("w", "in"), u8(dir).c_str());
    std::printf("  axiom run        %s\n  axiom test       %s\n  axiom add NAME --path DIR | --git URL [--tag T]\n",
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

int toolPkg(Interp& I, const std::string& cmd, const std::vector<std::string>& args) {
    std::error_code ec;
    try {
        if (cmd == "new") {
            if (args.empty()) { std::fprintf(stderr, "%s\n", T("użycie: axiom new NAZWA", "usage: axiom new NAME")); return 2; }
            fs::path dir = P(args[0]);
            if (fs::exists(dir, ec) && !fs::is_empty(dir, ec)) { std::fprintf(stderr, "axiom: %s '%s' %s\n", T("katalog", "directory"), args[0].c_str(), T("już istnieje i nie jest pusty", "already exists and is not empty")); return 1; }
            return doInit(fs::absolute(dir, ec), defaultName(dir));
        }
        if (cmd == "init") return doInit(fs::current_path(ec), args.empty() ? "" : args[0]);
        std::string rootS = findProjectRoot(".");
        if (rootS.empty()) { std::fprintf(stderr, "axiom %s: %s\n", cmd.c_str(), T("nie znaleziono axiom.toml (utwórz projekt: axiom init)", "axiom.toml not found (create a project: axiom init)")); return 1; }
        fs::path root = P(rootS);
        std::string tomlPath = u8(root / "axiom.toml");
        if (cmd == "install") return doInstall(I, root, false);
        if (cmd == "update") {
            if (!args.empty()) {   // aktualizacja wybranych pakietów git: usunięcie kopii i wpisu blokady
                for (auto& n : args) needName(n);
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
                if (validName(name)) fs::remove_all(root / ".axiom" / "pakiety" / P(name), ec);
            } else {
                needName(name);
                bool hasSrc = false;
                for (auto& kv : spec) if (kv.first == "path" || kv.first == "git") hasSrc = true;
                if (!hasSrc) pkgFail(T("podaj --path KATALOG albo --git URL", "give --path DIR or --git URL"));
                std::string v = "{ ";
                for (size_t k = 0; k < spec.size(); k++) v += (k ? ", " : "") + spec[k].first + " = " + tomlQuote(spec[k].second);
                v += " }";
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
