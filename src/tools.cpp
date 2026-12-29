// Axiom — narzędzia: axfmt (formatter), axdoc (dokumentacja z komentarzy ##), migrate (Python -> Axiom).
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "lexer.h"
#include "check.h"
#include "tools.h"
#include "interp.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <set>

namespace ax {

namespace fs = std::filesystem;

static fs::path toPath(const std::string& s) { return fs::u8path(s); }
static std::string fromPath(const fs::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

static std::vector<std::string> splitLines(const std::string& src) {
    std::vector<std::string> lines;
    std::string cur;
    for (char c : src) {
        if (c == '\n') { if (!cur.empty() && cur.back() == '\r') cur.pop_back(); lines.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) { if (cur.back() == '\r') cur.pop_back(); lines.push_back(cur); }
    return lines;
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r");
    return s.substr(a, b - a + 1);
}

static std::string rtrim(const std::string& s) {
    size_t b = s.find_last_not_of(" \t\r");
    return b == std::string::npos ? "" : s.substr(0, b + 1);
}

static bool startsWord(const std::string& s, const char* w) {
    size_t n = std::strlen(w);
    if (s.compare(0, n, w) != 0) return false;
    return s.size() == n || !(std::isalnum((unsigned char)s[n]) || s[n] == '_');
}

std::vector<std::string> collectAxFiles(const std::vector<std::string>& paths, bool onlyTests) {
    std::vector<std::string> out;
    auto hasTests = [](const std::string& f) {
        std::string src;
        if (!readAllFile(f, src)) return false;
        for (auto& l : splitLines(src)) {
            std::string t = trim(l);
            if (t.rfind("test \"", 0) == 0 || t.rfind("test '", 0) == 0) return true;
        }
        return false;
    };
    for (auto& p : paths) {
        std::error_code ec;
        fs::path fp = toPath(p);
        if (fs::is_directory(fp, ec)) {
            std::vector<std::string> found;
            for (auto it = fs::recursive_directory_iterator(fp, fs::directory_options::skip_permission_denied, ec);
                 it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (ec) break;
                const fs::path& q = it->path();
                std::string name = fromPath(q.filename());
                if (it->is_directory(ec) && (name == ".git" || name == "build" || name == "bin" || name == ".axcache" || name == "node_modules")) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (!it->is_regular_file(ec) || q.extension() != ".ax") continue;
                std::string f = fromPath(q);
                if (!onlyTests || hasTests(f)) found.push_back(f);
            }
            std::sort(found.begin(), found.end());
            out.insert(out.end(), found.begin(), found.end());
        } else {
            out.push_back(p);
        }
    }
    return out;
}

// ======================================================================= skaner kodu Axiom
// Przechodzi linię znak po znaku, rozróżniając kod, teksty (także potrójne, f/r/b) i komentarze
// (# do końca linii, /* */). Stan tekstu potrójnego i komentarza blokowego przechodzi między liniami.
struct AxScan {
    int brace = 0, paren = 0;
    bool inTriple = false, inBlock = false;
    char tripleQ = 0;
    char lastCode = 0;       // ostatni znaczący znak kodu w linii (poza komentarzem)
    bool codeSeen = false;   // czy linia zawiera kod (nie tylko komentarz)

    void line(const std::string& s) {
        lastCode = 0;
        codeSeen = false;
        size_t i = 0, n = s.size();
        while (i < n) {
            if (inBlock) {
                size_t e = s.find("*/", i);
                if (e == std::string::npos) return;
                inBlock = false;
                i = e + 2;
                continue;
            }
            if (inTriple) {
                size_t e = s.find(std::string(3, tripleQ), i);
                if (e == std::string::npos) return;
                inTriple = false;
                i = e + 3;
                codeSeen = true;
                lastCode = tripleQ;
                continue;
            }
            char c = s[i];
            if (c == '#') return;
            if (c == '/' && i + 1 < n && s[i + 1] == '*') { inBlock = true; i += 2; continue; }
            if (axIsTransposeQuote(s, i)) { codeSeen = true; lastCode = c; i++; continue; }
            if (c == '"' || c == '\'') {
                bool raw = false;
                for (size_t k = i; k > 0; k--) {
                    char pc = s[k - 1];
                    if (pc == 'r' || pc == 'R') raw = true;
                    else if (!(pc == 'f' || pc == 'F' || pc == 'b' || pc == 'B')) break;
                }
                codeSeen = true;
                lastCode = c;
                if (i + 2 < n && s[i + 1] == c && s[i + 2] == c) {
                    size_t e = s.find(std::string(3, c), i + 3);
                    if (e == std::string::npos) { inTriple = true; tripleQ = c; return; }
                    i = e + 3;
                    continue;
                }
                i++;
                while (i < n && s[i] != c) { if (s[i] == '\\' && !raw) i++; i++; }
                i++;
                continue;
            }
            if (c == '{') brace++;
            else if (c == '}') brace--;
            else if (c == '(' || c == '[') paren++;
            else if (c == ')' || c == ']') paren = std::max(0, paren - 1);
            if (c != ' ' && c != '\t') { lastCode = c; codeSeen = true; }
            i++;
        }
    }
};

// ======================================================================= axfmt
// Wcięcia 4 spacje według zagnieżdżenia { }, +1 poziom dla kontynuacji instrukcji (otwarte nawiasy,
// linia bez ';' / '{' / '}' / ',' na końcu); wyrównanie kontynuacji do kolumny za otwartym nawiasem
// albo do początku prawej strony (wiersze macierzy, klauzule zapytań) zostaje. Usuwa spacje na końcu linii, ogranicza puste linie,
// normalizuje końce linii do LF. Teksty wieloliniowe i komentarze blokowe zostają nietknięte.
std::string formatSource(const std::string& src) {
    auto lines = splitLines(src);
    AxScan sc;
    std::string out;
    int blank = 0;
    bool prevContinues = false;
    bool started = false;
    int stmtShift = 0, stmtBrace = 0;      // przesunięcie pierwszej linii instrukcji i poziom { } na jej początku
    std::set<int> columns;                 // kolumny, do których można wyrównać kontynuację instrukcji
    auto addColumns = [&](const std::string& t, int indent) {
        for (size_t i = 0; i < t.size(); i++) {
            const bool open = t[i] == '(' || t[i] == '[';
            const bool rhs = i > 0 && t[i] == ' ' && (t[i - 1] == '=' || (t[i - 1] == '>' && i > 1 && t[i - 2] == '=') || t.compare(0, i + 1, "return ") == 0);
            if (open || rhs) columns.insert(indent + (int)i + 1);
        }
    };
    for (auto& raw : lines) {
        if (sc.inTriple || sc.inBlock) {   // wnętrze tekstu potrójnego / komentarza: bez zmian
            out += raw + "\n";
            sc.line(raw);
            continue;
        }
        std::string t = trim(raw);
        if (t.empty()) {
            if (started) blank++;
            continue;
        }
        if (blank) {
            int maxBlank = sc.brace > 0 ? 1 : 2;
            for (int i = 0; i < std::min(blank, maxBlank); i++) out += "\n";
            blank = 0;
        }
        started = true;
        int lvl = sc.brace;
        if (t[0] == '}') lvl--;
        bool closer = t[0] == ')' || t[0] == ']';
        bool noCont = t[0] == '{' || t[0] == '}' || startsWord(t, "case") || startsWord(t, "elif") ||
                      startsWord(t, "else") || startsWord(t, "except") || startsWord(t, "finally");
        const bool inside = sc.paren > 0 || prevContinues;
        const bool cont = sc.paren > 0 ? !closer : prevContinues && !noCont;
        if (cont) lvl++;
        int indent = 4 * std::max(0, lvl);
        const size_t lead = raw.find_first_not_of(' ');      // tabulatory: samo wcięcie wynikające z poziomu
        const bool spaces = lead != std::string::npos && raw[lead] != '\t';
        if (!inside) { stmtShift = spaces ? indent - (int)lead : 0; stmtBrace = sc.brace; columns.clear(); }
        else if (cont && spaces && sc.brace == stmtBrace && t[0] != '#' && columns.count((int)lead + stmtShift)) indent = std::max(indent, (int)lead + stmtShift);
        addColumns(t, indent);
        out += std::string((size_t)indent, ' ') + t + "\n";
        int parenBefore = sc.paren;
        sc.line(t);
        (void)parenBefore;
        if (sc.codeSeen) {
            char lc = sc.lastCode;
            prevContinues = !(lc == ';' || lc == '{' || lc == '}' || lc == ',') && t[0] != '@' && sc.paren == 0 && !sc.inTriple;
            // komentarz dokumentacyjny i dekoratory nie przedłużają instrukcji
        }
    }
    // dokładnie jeden znak nowej linii na końcu
    while (out.size() > 1 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n') out.pop_back();
    if (out.empty()) return out;
    if (out.back() != '\n') out += "\n";
    return out;
}

int toolFmt(const std::vector<std::string>& args) {
    bool check = false, toStdout = false;
    std::vector<std::string> paths;
    for (auto& a : args) {
        if (a == "--check") check = true;
        else if (a == "--stdout" || a == "-") toStdout = true;
        else paths.push_back(a);
    }
    if (paths.empty()) {
        std::fprintf(stderr, "%s\n", L("użycie: axiom fmt [--check] [--stdout] <plik.ax|katalog...>",
                                       "usage: axiom fmt [--check] [--stdout] <file.ax|dir...>"));
        return 2;
    }
    int changed = 0, errors = 0;
    for (auto& f : collectAxFiles(paths, false)) {
        std::string src;
        if (!readAllFile(f, src)) { std::fprintf(stderr, "axiom fmt: %s%s'\n", tr("nie można otworzyć pliku '").c_str(), f.c_str()); errors++; continue; }
        std::string res = formatSource(src);
        if (toStdout) { std::fwrite(res.data(), 1, res.size(), stdout); continue; }
        if (res == src) continue;
        changed++;
        if (check) { std::printf("%s: %s\n", f.c_str(), L("wymaga formatowania", "needs formatting")); continue; }
        if (!writeAllFile(f, res)) { errors++; continue; }
        std::printf("%s: %s\n", f.c_str(), L("sformatowano", "formatted"));
    }
    std::fflush(stdout);
    if (errors) return 2;
    return check && changed ? 1 : 0;
}

// ======================================================================= axdoc
// Komentarze ## bezpośrednio przed deklaracją (fun, met, con, class, struct, interface, enum, const,
// type, pole klasy) opisują ją. Komentarze ## na początku pliku, oddzielone pustą linią, opisują moduł.
std::string generateDoc(const std::string& src, const std::string& name) {
    auto lines = splitLines(src);
    struct Item { std::string kind, sig, doc; int depth; };
    struct ClassDoc { std::string kind, sig, doc; std::vector<Item> members; };
    std::string moduleDoc;
    std::vector<Item> functions, constants;
    std::vector<ClassDoc> classes;
    std::vector<std::string> pending;
    std::vector<std::pair<int, size_t>> classStack;   // (głębokość ciała, indeks w classes)
    bool seenDecl = false;
    AxScan sc;
    auto joinDoc = [](const std::vector<std::string>& d) {
        std::string o;
        for (auto& l : d) { o += l; o += "\n"; }
        return o;
    };
    for (size_t li = 0; li < lines.size(); li++) {
        std::string t = trim(lines[li]);
        int depth = sc.brace;
        bool inside = sc.inTriple || sc.inBlock;
        if (!inside) {
            while (!classStack.empty() && depth < classStack.back().first) classStack.pop_back();
            if (t.rfind("##", 0) == 0) {
                std::string d = t.substr(2);
                if (!d.empty() && d[0] == ' ') d.erase(0, 1);
                pending.push_back(d);
                sc.line(lines[li]);
                continue;
            }
            if (t.empty()) {
                if (!seenDecl && !pending.empty() && moduleDoc.empty()) { moduleDoc = joinDoc(pending); pending.clear(); }
                sc.line(lines[li]);
                continue;
            }
            if (t[0] == '@') { sc.line(lines[li]); continue; }   // dekorator: dokumentacja czeka na deklarację
            std::string s = t;
            if (startsWord(s, "pub")) s = trim(s.substr(3));
            std::string kind;
            for (const char* k : {"public", "private", "protected", "static", "async"}) {
                if (startsWord(s, k)) { kind += std::string(k) + " "; s = trim(s.substr(std::strlen(k))); }
            }
            std::string decl;
            for (const char* k : {"fun", "met", "con", "class", "struct", "interface", "enum", "const", "type", "prop"})
                if (startsWord(s, k) || (std::string(k) != "type" && s.rfind(std::string(k) + "(", 0) == 0)) { decl = k; break; }
            bool isField = false;
            if (decl.empty() && !classStack.empty() && depth == classStack.back().first) {
                size_t c = s.find(':');
                size_t id = 0;
                while (id < s.size() && (std::isalnum((unsigned char)s[id]) || s[id] == '_' || (unsigned char)s[id] >= 0x80)) id++;
                if (id > 0 && c != std::string::npos && trim(s.substr(id, c - id)).empty()) isField = true;
            }
            if (!decl.empty() || isField) {
                seenDecl = true;
                // sygnatura: do pierwszego '{' na poziomie 0 nawiasów (albo ';')
                std::string sig;
                int par = 0;
                for (char c : s) {
                    if (c == '(' || c == '[' || c == '<') par++;
                    else if (c == ')' || c == ']' || c == '>') par--;
                    if (par <= 0 && (c == '{' || c == ';')) break;
                    sig += c;
                }
                sig = kind + trim(sig);
                if (isField) { size_t eq = sig.find(" ="); if (eq != std::string::npos) sig = trim(sig.substr(0, eq)); }
                std::string doc = joinDoc(pending);
                pending.clear();
                // nazwy prywatne (_x) pomijamy, chyba że mają dokumentację
                bool priv = false;
                {
                    size_t sp = s.find_first_of(" (<");
                    std::string rest = sp == std::string::npos ? "" : trim(s.substr(sp));
                    if (decl == "fun" || decl == "met") {
                        if (!rest.empty() && rest[0] == '(') { size_t cl = rest.find(')'); rest = cl == std::string::npos ? "" : trim(rest.substr(cl + 1)); }
                        priv = !rest.empty() && rest[0] == '_' && rest.rfind("__", 0) != 0;
                    }
                    if (isField) priv = s[0] == '_';
                    if (kind.find("private") != std::string::npos) priv = true;
                }
                bool opensClass = decl == "class" || decl == "struct" || decl == "interface" || decl == "enum";
                if (opensClass) {
                    if (classStack.empty() || depth == 0) {
                        classes.push_back({decl, sig, doc, {}});
                        classStack.push_back({depth + 1, classes.size() - 1});
                    }
                } else if (!priv || !doc.empty()) {
                    Item it{isField ? "field" : decl, sig, doc, depth};
                    if (!classStack.empty() && depth == classStack.back().first) classes[classStack.back().second].members.push_back(it);
                    else if (depth == 0) (decl == "const" || decl == "type" ? constants : functions).push_back(it);
                }
            } else {
                pending.clear();
                seenDecl = seenDecl || depth == 0;
            }
        }
        sc.line(lines[li]);
    }
    std::string md = "# " + std::string(L("Moduł", "Module")) + " `" + name + "`\n\n";
    if (!moduleDoc.empty()) md += moduleDoc + "\n";
    auto item = [&](const Item& it, const char* h) {
        md += std::string(h) + " `" + it.sig + "`\n\n";
        if (!it.doc.empty()) md += it.doc + "\n";
    };
    if (!constants.empty()) {
        md += std::string("## ") + L("Stałe i typy", "Constants and types") + "\n\n";
        for (auto& c : constants) item(c, "###");
    }
    if (!functions.empty()) {
        md += std::string("## ") + L("Funkcje", "Functions") + "\n\n";
        for (auto& f : functions) item(f, "###");
    }
    if (!classes.empty()) {
        md += std::string("## ") + L("Typy", "Types") + "\n\n";
        for (auto& c : classes) {
            md += "### `" + c.sig + "`\n\n";
            if (!c.doc.empty()) md += c.doc + "\n";
            for (auto& m : c.members) item(m, "####");
        }
    }
    return md;
}

int toolDoc(const std::vector<std::string>& args) {
    std::string outPath;
    std::vector<std::string> paths;
    for (size_t i = 0; i < args.size(); i++) {
        if ((args[i] == "-o" || args[i] == "--out") && i + 1 < args.size()) outPath = args[++i];
        else paths.push_back(args[i]);
    }
    if (paths.empty()) {
        std::fprintf(stderr, "%s\n", L("użycie: axiom doc <plik.ax|katalog...> [-o wynik.md|katalog]",
                                       "usage: axiom doc <file.ax|dir...> [-o out.md|dir]"));
        return 2;
    }
    auto files = collectAxFiles(paths, false);
    std::error_code ec;
    bool outDir = !outPath.empty() && (files.size() > 1 || fs::is_directory(toPath(outPath), ec));
    if (outDir) fs::create_directories(toPath(outPath), ec);
    std::string all;
    for (auto& f : files) {
        std::string src;
        if (!readAllFile(f, src)) { std::fprintf(stderr, "axiom doc: '%s'?\n", f.c_str()); return 2; }
        std::string stem = fromPath(toPath(f).stem());
        std::string md = generateDoc(src, stem);
        if (outDir) {
            std::string target = fromPath(toPath(outPath) / toPath(stem + ".md"));
            writeAllFile(target, md);
            std::printf("%s -> %s\n", f.c_str(), target.c_str());
        } else {
            if (!all.empty()) all += "\n---\n\n";
            all += md;
        }
    }
    if (!outDir) {
        if (outPath.empty()) std::fwrite(all.data(), 1, all.size(), stdout);
        else { writeAllFile(outPath, all); std::printf("-> %s\n", outPath.c_str()); }
    }
    std::fflush(stdout);
    return 0;
}

// ======================================================================= migrate (Python -> Axiom)
namespace {

struct Seg { bool code; std::string text; };   // fragment linii: kod albo tekst/komentarz

// Dzieli logiczną linię Pythona na fragmenty kodu i literały tekstowe / komentarz.
std::vector<Seg> segments(const std::string& s) {
    std::vector<Seg> out;
    std::string cur;
    size_t i = 0, n = s.size();
    auto flush = [&](bool code) { if (!cur.empty()) { out.push_back({code, cur}); cur.clear(); } };
    while (i < n) {
        char c = s[i];
        if (c == '#') { flush(true); out.push_back({false, s.substr(i)}); return out; }
        if (c == '"' || c == '\'') {
            // prefiks (f, r, b, rb...) należy do tekstu
            size_t ps = cur.size();
            while (ps > 0 && std::strchr("fFrRbBuU", cur[ps - 1]) &&
                   (ps == 1 || !(std::isalnum((unsigned char)cur[ps - 2]) || cur[ps - 2] == '_'))) ps--;
            bool raw = cur.find_first_of("rR", ps) != std::string::npos;
            std::string prefix = cur.substr(ps);
            cur.resize(ps);
            flush(true);
            std::string str = prefix;
            if (i + 2 < n && s[i + 1] == c && s[i + 2] == c) {
                size_t e = s.find(std::string(3, c), i + 3);
                if (e == std::string::npos) e = n - 3;
                str += s.substr(i, e + 3 - i);
                i = e + 3;
            } else {
                size_t j = i + 1;
                while (j < n && s[j] != c) { if (s[j] == '\\' && !raw) j++; j++; }
                str += s.substr(i, std::min(n, j + 1) - i);
                i = j + 1;
            }
            out.push_back({false, str});
            continue;
        }
        cur += c;
        i++;
    }
    flush(true);
    return out;
}

bool identChar(char c) { return std::isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; }

// Zamiana całych słów w kodzie.
std::string replaceWord(const std::string& s, const std::string& from, const std::string& to) {
    std::string o;
    size_t i = 0;
    while (i < s.size()) {
        if (s.compare(i, from.size(), from) == 0 && (i == 0 || (!identChar(s[i - 1]) && s[i - 1] != '.')) &&
            (i + from.size() >= s.size() || !identChar(s[i + from.size()]))) {
            o += to;
            i += from.size();
        } else o += s[i++];
    }
    return o;
}

std::string joinSegs(const std::vector<Seg>& v) {
    std::string o;
    for (auto& s : v) o += s.text;
    return o;
}

struct PyLine {
    int lineNo;
    int indent;
    std::string text;      // logiczna linia (bez wcięcia)
    std::string comment;   // komentarz na końcu
};

} // namespace

std::string migratePython(const std::string& src, std::vector<std::string>& report) {
    auto raw = splitLines(src);
    // ---- 1. logiczne linie (nawiasy, '\', teksty potrójne)
    std::vector<PyLine> lines;
    std::vector<std::pair<int, std::string>> blanksAndComments;   // zachowujemy komentarze z pustych linii
    for (size_t i = 0; i < raw.size(); i++) {
        std::string l = raw[i];
        std::string t = trim(l);
        int indent = 0;
        for (char c : l) { if (c == ' ') indent++; else if (c == '\t') indent = (indent / 8 + 1) * 8; else break; }
        if (t.empty() || t[0] == '#') {
            lines.push_back({(int)i + 1, -1, t, ""});
            continue;
        }
        int lineNo = (int)i + 1;
        std::string text = t;
        // kontynuacja: otwarte nawiasy / tekst potrójny / '\' na końcu
        for (;;) {
            int depth = 0;
            bool inTriple = false;
            char tq = 0;
            for (size_t k = 0; k < text.size(); k++) {
                char c = text[k];
                if (inTriple) {
                    if (text.compare(k, 3, std::string(3, tq)) == 0) { inTriple = false; k += 2; }
                    continue;
                }
                if (c == '#') break;
                if (c == '"' || c == '\'') {
                    if (text.compare(k, 3, std::string(3, c)) == 0) { inTriple = true; tq = c; k += 2; continue; }
                    k++;
                    while (k < text.size() && text[k] != c) { if (text[k] == '\\') k++; k++; }
                    continue;
                }
                if (c == '(' || c == '[' || c == '{') depth++;
                else if (c == ')' || c == ']' || c == '}') depth--;
            }
            bool backslash = !text.empty() && text.back() == '\\' && !inTriple;
            if ((depth > 0 || inTriple || backslash) && i + 1 < raw.size()) {
                if (backslash) text.pop_back();
                i++;
                text += inTriple ? "\n" + raw[i] : (backslash ? " " : "\n") + (inTriple ? raw[i] : trim(raw[i]));
                continue;
            }
            break;
        }
        // komentarz końcowy
        std::string comment;
        auto segs = segments(text);
        if (!segs.empty() && !segs.back().code && segs.back().text[0] == '#') {
            comment = segs.back().text;
            segs.pop_back();
            text = rtrim(joinSegs(segs));
        }
        lines.push_back({lineNo, indent, text, comment});
    }

    // ---- 2. konwersja linii
    std::string out;
    std::vector<std::string> held;   // puste linie i komentarze czekające na zamknięcie bloków
    struct Block { int indent; bool isClass; std::string kind; };
    std::vector<Block> stack;
    std::vector<std::string> pendingDecorators;
    bool nextIsStatic = false, nextIsClassMethod = false;
    auto ind = [](size_t lvl) { return std::string(4 * lvl, ' '); };
    auto note = [&](int line, const std::string& msg) { report.push_back(std::to_string(line) + ": " + msg); };
    bool expectDocstring = true;   // pierwszy tekst w module / funkcji / klasie -> komentarz ##

    std::function<std::string(std::string, int)> convertCode;
    convertCode = [&](std::string code, int lineNo) -> std::string {
        auto segs = segments(code);
        for (auto& sg : segs) {
            if (!sg.code) {
                // f-string: wyrażenia w { } też konwertujemy (self -> this, None -> none ...)
                size_t q = sg.text.find_first_of("\"'");
                std::string prefix = q == std::string::npos ? "" : sg.text.substr(0, q);
                if (prefix.find_first_of("fF") != std::string::npos) {
                    std::string& s = sg.text;
                    std::string o;
                    for (size_t k = 0; k < s.size(); k++) {
                        if (s[k] == '{' && k + 1 < s.size() && s[k + 1] == '{') { o += "{{"; k++; continue; }
                        if (s[k] == '{') {
                            int depth = 1;
                            size_t e = k + 1;
                            for (; e < s.size() && depth; e++) { if (s[e] == '{') depth++; else if (s[e] == '}') depth--; }
                            std::string inner = s.substr(k + 1, e - k - 2);
                            // specyfikacja formatu po ':' / '!' na poziomie 0 zostaje bez zmian
                            size_t cut = std::string::npos;
                            int d2 = 0;
                            for (size_t m = 0; m < inner.size(); m++) {
                                char c = inner[m];
                                if (c == '(' || c == '[' || c == '{') d2++;
                                else if (c == ')' || c == ']' || c == '}') d2--;
                                else if ((c == ':' || c == '!') && d2 == 0 && !(c == '!' && m + 1 < inner.size() && inner[m + 1] == '=')) { cut = m; break; }
                            }
                            std::string expr = cut == std::string::npos ? inner : inner.substr(0, cut);
                            std::string spec = cut == std::string::npos ? "" : inner.substr(cut);
                            o += "{" + convertCode(expr, lineNo) + spec + "}";
                            k = e - 1;
                            continue;
                        }
                        o += s[k];
                    }
                    s = o;
                }
                // f-stringi zostają; tekst b"..." — w Axiom etapu 1 brak, raport
                if (sg.text.size() > 1 && (sg.text[0] == 'b' || sg.text[0] == 'B') && (sg.text[1] == '"' || sg.text[1] == '\''))
                    note(lineNo, L("literał b\"...\" — sprawdź obsługę bytes", "b\"...\" literal — check bytes support"));
                continue;
            }
            std::string& s = sg.text;
            s = replaceWord(s, "None", "none");
            s = replaceWord(s, "True", "true");
            s = replaceWord(s, "False", "false");
            s = replaceWord(s, "self", "this");
            // super().__init__( -> super().con(
            for (size_t p; (p = s.find("super().__init__")) != std::string::npos;) s.replace(p, 16, "super().con");
            // pusty słownik {} -> {:}
            for (size_t p = 0; (p = s.find("{}", p)) != std::string::npos; p += 3) s.replace(p, 2, "{:}");
            // XOR: w Axiom '^' to potęga
            for (size_t p = 0; (p = s.find('^', p)) != std::string::npos;) {
                if (p + 1 < s.size() && s[p + 1] == '=') {
                    note(lineNo, L("'^=' (XOR w Pythonie) — w Axiom '^' to potęga; użyj x = x xor y",
                                   "'^=' (XOR in Python) — in Axiom '^' is power; use x = x xor y"));
                    p += 2;
                    continue;
                }
                bool spBefore = p > 0 && s[p - 1] == ' ', spAfter = p + 1 < s.size() && s[p + 1] == ' ';
                std::string rep = std::string(spBefore ? "" : " ") + "xor" + (spAfter ? "" : " ");
                s.replace(p, 1, rep);
                p += rep.size();
            }
        }
        // lambda x: expr -> lambda x => expr (dwukropek na poziomie 0 nawiasów od 'lambda')
        std::string joined;
        for (size_t si = 0; si < segs.size(); si++) {
            if (!segs[si].code) continue;
            std::string& s = segs[si].text;
            size_t p = 0;
            while ((p = s.find("lambda", p)) != std::string::npos) {
                bool word = (p == 0 || !identChar(s[p - 1])) && (p + 6 >= s.size() || !identChar(s[p + 6]));
                if (!word) { p += 6; continue; }
                int depth = 0;
                size_t q = p + 6;
                for (; q < s.size(); q++) {
                    if (s[q] == '(' || s[q] == '[' || s[q] == '{') depth++;
                    else if (s[q] == ')' || s[q] == ']' || s[q] == '}') { if (--depth < 0) break; }
                    else if (s[q] == ':' && depth == 0) break;
                }
                if (q < s.size() && s[q] == ':') { s.replace(q, 1, " =>"); }
                p += 6;
            }
        }
        return joinSegs(segs);
    };

    for (size_t li = 0; li < lines.size(); li++) {
        PyLine& L0 = lines[li];
        if (L0.indent < 0) {   // pusta linia / sam komentarz — wypiszemy po zamknięciu bloków
            held.push_back(L0.text);
            continue;
        }
        // zamknięcie bloków
        std::string t = L0.text;
        bool continuation = startsWord(t, "elif") || startsWord(t, "else") || startsWord(t, "except") || startsWord(t, "finally");
        std::string closing;
        while (!stack.empty() && L0.indent <= stack.back().indent) {
            stack.pop_back();
            if (continuation && !stack.empty() && L0.indent == stack.back().indent + 0 && false) break;
            closing += ind(stack.size()) + "}\n";
        }
        auto flushHeld = [&]() {
            for (auto& h : held) out += h.empty() ? "\n" : ind(stack.size()) + h + "\n";
            held.clear();
        };
        // "} else {" w jednej linii
        if (continuation && !closing.empty()) {
            closing.resize(closing.size() - 1);   // bez ostatniego \n — dopiszemy " else ..."
            for (auto& h : held) if (!h.empty()) out += ind(stack.size() + 1) + h + "\n";   // komentarze przed else
            held.clear();
            out += closing + " ";
        } else {
            out += closing;
            flushHeld();
            out += ind(stack.size());
        }
        // docstring
        if (expectDocstring && (t.rfind("\"\"\"", 0) == 0 || t.rfind("'''", 0) == 0 || t.rfind("r\"\"\"", 0) == 0)) {
            std::string body = t.substr(t[0] == 'r' ? 4 : 3);
            if (body.size() >= 3) body.resize(body.size() - 3);
            out.erase(out.size() - ind(stack.size()).size());
            for (auto& dl : splitLines(body)) {
                std::string d = trim(dl);
                out += ind(stack.size()) + (d.empty() ? "##" : "## " + d) + "\n";
            }
            expectDocstring = false;
            continue;
        }
        expectDocstring = false;
        std::string comment = L0.comment.empty() ? "" : "  " + L0.comment;
        // dekoratory
        if (t[0] == '@') {
            if (t == "@staticmethod") { nextIsStatic = true; out.erase(out.size() - ind(stack.size()).size()); continue; }
            if (t == "@classmethod") {
                nextIsClassMethod = true;
                note(L0.lineNo, L("@classmethod — w Axiom użyj 'fun' (statycznej) i nazwy klasy zamiast cls",
                                  "@classmethod — in Axiom use a static 'fun' and the class name instead of cls"));
                out.erase(out.size() - ind(stack.size()).size());
                continue;
            }
            if (t == "@property")
                note(L0.lineNo, L("@property — w Axiom użyj właściwości: prop nazwa: T { get { ... } }",
                                  "@property — in Axiom use a property: prop name: T { get { ... } }"));
            out += convertCode(t, L0.lineNo) + comment + "\n";
            continue;
        }
        // nagłówek bloku: ostatni dwukropek na poziomie 0 nawiasów poza tekstami
        static const char* blockKw[] = {"if", "elif", "else", "for", "while", "def", "class", "try", "except", "finally",
                                        "with", "async", "match", "case", nullptr};
        bool isBlock = false;
        for (int k = 0; blockKw[k]; k++) if (startsWord(t, blockKw[k])) isBlock = true;
        size_t colon = std::string::npos;
        if (isBlock) {
            auto segs = segments(t);
            size_t off = 0;
            int depth = 0;
            bool lambdaPending = false;
            for (auto& sg : segs) {
                if (sg.code) {
                    for (size_t k = 0; k < sg.text.size(); k++) {
                        char c = sg.text[k];
                        if (c == '(' || c == '[' || c == '{') depth++;
                        else if (c == ')' || c == ']' || c == '}') depth--;
                        else if (depth == 0 && sg.text.compare(k, 6, "lambda") == 0) lambdaPending = true;
                        else if (c == ':' && depth == 0) {
                            if (lambdaPending) { lambdaPending = false; continue; }
                            if (k + 1 < sg.text.size() && sg.text[k + 1] == '=') continue;   // :=
                            colon = off + k;
                            goto found;
                        }
                    }
                }
                off += sg.text.size();
            }
        found:;
        }
        if (isBlock && colon != std::string::npos) {
            std::string header = rtrim(t.substr(0, colon));
            std::string body = trim(t.substr(colon + 1));
            bool inClass = !stack.empty() && stack.back().isClass;
            std::string kind;
            if (startsWord(header, "def") || startsWord(header, "async def")) {
                bool isAsync = startsWord(header, "async");
                std::string h = trim(header.substr(isAsync ? 9 : 3));
                // typ zwracany -> fun(T)
                std::string ret;
                size_t arrow = h.rfind("->");
                if (arrow != std::string::npos && h.find(')', arrow) == std::string::npos) {
                    ret = trim(h.substr(arrow + 2));
                    h = rtrim(h.substr(0, arrow));
                }
                size_t lp = h.find('(');
                std::string name = trim(h.substr(0, lp));
                std::string params = lp == std::string::npos ? "()" : h.substr(lp);
                std::string kw = "fun";
                if (inClass && !nextIsStatic && !nextIsClassMethod) {
                    // usuwamy pierwszy parametr (self)
                    std::string inner = params.substr(1, params.size() - 2);
                    size_t comma = inner.find(',');
                    std::string first = trim(comma == std::string::npos ? inner : inner.substr(0, comma));
                    if (first == "self" || first.rfind("self:", 0) == 0) {
                        inner = comma == std::string::npos ? "" : trim(inner.substr(comma + 1));
                        params = "(" + inner + ")";
                        kw = "met";
                    }
                }
                if (nextIsClassMethod) {
                    std::string inner = params.substr(1, params.size() - 2);
                    size_t comma = inner.find(',');
                    inner = comma == std::string::npos ? "" : trim(inner.substr(comma + 1));
                    params = "(" + inner + ")";
                }
                nextIsStatic = nextIsClassMethod = false;
                std::string conv = convertCode(params, L0.lineNo);
                if (kw == "met" && name == "__init__") header = "con" + conv;
                else header = std::string(isAsync ? "async " : "") + kw + (ret.empty() ? "" : "(" + convertCode(ret, L0.lineNo) + ")") +
                              " " + name + conv;
                kind = "def";
                expectDocstring = true;
            } else if (startsWord(header, "class")) {
                std::string h = header;
                for (const char* b : {"(object)", "(Object)"}) { size_t p = h.find(b); if (p != std::string::npos) h.erase(p, std::strlen(b)); }
                for (const char* b : {"(list", "(dict", "(set", "(str", "(int", "(tuple"})
                    if (h.find(b) != std::string::npos)
                        note(L0.lineNo, L("dziedziczenie po typie wbudowanym nie jest jeszcze obsługiwane (etap 2)",
                                          "inheriting from a built-in type is not supported yet (stage 2)"));
                if (h.find("Enum)") != std::string::npos)
                    note(L0.lineNo, L("klasa Enum — w Axiom użyj 'enum Nazwa { A, B = 2 }'", "Enum class — in Axiom use 'enum Name { A, B = 2 }'"));
                if (h.find("@dataclass") != std::string::npos || (li > 0 && false)) {}
                header = convertCode(h, L0.lineNo);
                kind = "class";
                expectDocstring = true;
            } else if (startsWord(header, "match") || startsWord(header, "case")) {
                note(L0.lineNo, L("match/case — w Axiom: match x { case wzorzec => { ... } } (przepisz ręcznie)",
                                  "match/case — in Axiom: match x { case pattern => { ... } } (rewrite by hand)"));
                header = convertCode(header, L0.lineNo);
            } else {
                header = convertCode(header, L0.lineNo);
            }
            if (!body.empty()) {
                // jednolinijkowiec: if x: y = 1
                std::string b = convertCode(body, L0.lineNo);
                if (b == "pass") out += header + " { }" + comment + "\n";
                else out += header + " { " + b + "; }" + comment + "\n";
                expectDocstring = false;
                continue;
            }
            out += header + " {" + comment + "\n";
            stack.push_back({L0.indent, kind == "class", kind});
            continue;
        }
        // zwykła instrukcja
        std::string conv = convertCode(t, L0.lineNo);
        // raporty
        if (startsWord(t, "import") || startsWord(t, "from")) {
            static const std::set<std::string> known = {"math", "time", "random", "sys", "os", "json", "re", "collections"};
            std::string mod = trim(t.substr(startsWord(t, "import") ? 6 : 4));
            mod = mod.substr(0, mod.find_first_of(" .,"));
            if (!known.count(mod))
                note(L0.lineNo, std::string(L("moduł Pythona '", "Python module '")) + mod +
                                    L("' — w Axiom może nie istnieć (import py \"...\" planowany w etapie 6)",
                                      "' — may not exist in Axiom (import py \"...\" is planned for stage 6)"));
        }
        if (startsWord(t, "yield"))
            note(L0.lineNo, L("yield — generatory w etapie 1 są obliczane zachłannie (bez nieskończonych)",
                              "yield — generators are eager in stage 1 (no infinite generators)"));
        for (const char* bad : {"exec(", "eval(", "__slots__", "globals()", "locals()"})
            if (t.find(bad) != std::string::npos)
                note(L0.lineNo, std::string("'") + bad + L("' — brak odpowiednika w Axiom", "' — no Axiom equivalent"));
        out += conv + ";" + comment + "\n";
    }
    while (!stack.empty()) { stack.pop_back(); out += ind(stack.size()) + "}\n"; }
    for (auto& h : held) out += h.empty() ? "\n" : h + "\n";
    return out;
}

int toolMigrate(const std::vector<std::string>& args) {
    std::string in, outPath;
    for (size_t i = 0; i < args.size(); i++) {
        if ((args[i] == "-o" || args[i] == "--out") && i + 1 < args.size()) outPath = args[++i];
        else in = args[i];
    }
    if (in.empty()) {
        std::fprintf(stderr, "%s\n", L("użycie: axiom migrate <plik.py> [-o wynik.ax]", "usage: axiom migrate <file.py> [-o out.ax]"));
        return 2;
    }
    std::string src;
    if (!readAllFile(in, src)) { std::fprintf(stderr, "axiom migrate: %s%s'\n", tr("nie można otworzyć pliku '").c_str(), in.c_str()); return 2; }
    if (outPath.empty()) {
        outPath = in;
        size_t dot = outPath.rfind('.');
        if (dot != std::string::npos && outPath.find_first_of("/\\", dot) == std::string::npos) outPath.resize(dot);
        outPath += ".ax";
    }
    std::vector<std::string> report;
    bool matlab = in.size() > 2 && (in.compare(in.size() - 2, 2, ".m") == 0 || in.compare(in.size() - 2, 2, ".M") == 0);
    std::string res = matlab ? migrateMatlab(src, report) : migratePython(src, report);
    std::string header = std::string("# ") + L("Przekonwertowano z ", "Converted from ") + in + L(" przez axiom migrate", " by axiom migrate") + "\n";
    if (!report.empty()) {
        header += std::string("# ") + L("Do ręcznego sprawdzenia:", "Needs manual review:") + "\n";
        for (auto& r : report) header += "#   " + std::string(L("linia ", "line ")) + r + "\n";
    }
    res = formatSource(header + "\n" + res);
    try { addMissingMarks(res, outPath); } catch (SyntaxError&) {}      // kod do ręcznej poprawki zostaje bez zmian
    if (outPath == "-") std::fwrite(res.data(), 1, res.size(), stdout);
    else if (!writeAllFile(outPath, res)) { std::fprintf(stderr, "axiom migrate: '%s'?\n", outPath.c_str()); return 2; }
    else std::printf("%s -> %s\n", in.c_str(), outPath.c_str());
    if (!report.empty()) {
        std::printf("%s (%zu):\n", L("Miejsca do ręcznego sprawdzenia", "Places to review manually"), report.size());
        for (auto& r : report) std::printf("  %s:%s\n", in.c_str(), r.c_str());
    }
    std::fflush(stdout);
    return 0;
}

} // namespace ax
