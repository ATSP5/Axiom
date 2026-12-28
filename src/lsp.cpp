// Axiom — serwer języka (Language Server Protocol) po stdio: axiom lsp
// Diagnostyka składni na bieżąco, podpowiedzi, przejdź do definicji, podgląd (hover) z komentarzy ##,
// symbole dokumentu, formatowanie (axfmt), znajdź użycia, zmiana nazwy.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "json.h"
#include "interp.h"
#include "parser.h"
#include "tools.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace ax {

// ======================================================================= JSON
static void dumpStr(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
                else out += (char)c;
        }
    }
    out += '"';
}

static void dumpJson(std::string& out, const Json& j) {
    switch (j.t) {
        case Json::T::Null: out += "null"; break;
        case Json::T::Bool: out += j.b ? "true" : "false"; break;
        case Json::T::Num: {
            if (j.n == std::floor(j.n) && std::fabs(j.n) < 9e15) out += std::to_string((int64_t)j.n);
            else { char b[32]; std::snprintf(b, sizeof b, "%.17g", j.n); out += b; }
            break;
        }
        case Json::T::Str: dumpStr(out, j.s); break;
        case Json::T::Arr:
            out += '[';
            for (size_t i = 0; i < j.a.size(); i++) { if (i) out += ','; dumpJson(out, j.a[i]); }
            out += ']';
            break;
        case Json::T::Obj:
            out += '{';
            for (size_t i = 0; i < j.o.size(); i++) {
                if (i) out += ',';
                dumpStr(out, j.o[i].first);
                out += ':';
                dumpJson(out, j.o[i].second);
            }
            out += '}';
            break;
    }
}

std::string Json::dump() const { std::string o; dumpJson(o, *this); return o; }

namespace {
struct JParser {
    const std::string& s;
    size_t i = 0;
    bool ok = true;
    void ws() { while (i < s.size() && std::isspace((unsigned char)s[i])) i++; }
    Json value() {
        ws();
        if (i >= s.size()) { ok = false; return Json(); }
        char c = s[i];
        if (c == '{') {
            i++;
            Json o = Json::obj();
            ws();
            if (i < s.size() && s[i] == '}') { i++; return o; }
            for (;;) {
                ws();
                if (i >= s.size() || s[i] != '"') { ok = false; return o; }
                std::string k = string();
                ws();
                if (i >= s.size() || s[i] != ':') { ok = false; return o; }
                i++;
                o.o.emplace_back(k, value());
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == '}') { i++; return o; }
                ok = false;
                return o;
            }
        }
        if (c == '[') {
            i++;
            Json a = Json::arr();
            ws();
            if (i < s.size() && s[i] == ']') { i++; return a; }
            for (;;) {
                a.a.push_back(value());
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == ']') { i++; return a; }
                ok = false;
                return a;
            }
        }
        if (c == '"') return Json(string());
        if (s.compare(i, 4, "true") == 0) { i += 4; return Json(true); }
        if (s.compare(i, 5, "false") == 0) { i += 5; return Json(false); }
        if (s.compare(i, 4, "null") == 0) { i += 4; return Json(); }
        char* end = nullptr;
        double d = std::strtod(s.c_str() + i, &end);
        if (end == s.c_str() + i) { ok = false; return Json(); }
        i = end - s.c_str();
        return Json(d);
    }
    std::string string() {
        std::string out;
        i++;   // "
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) break;
            char e = s[i++];
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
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
                default: out += e;
            }
        }
        i++;
        return out;
    }
};
} // namespace

Json Json::parse(const std::string& text) {
    JParser p{text};
    Json j = p.value();
    return p.ok ? j : Json();
}

// ======================================================================= transport (Content-Length)
bool readMessage(std::string& body) {
    size_t len = 0;
    std::string line;
    for (;;) {
        line.clear();
        int c;
        while ((c = std::fgetc(stdin)) != EOF && c != '\n') line += (char)c;
        if (c == EOF) return false;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        if (line.rfind("Content-Length:", 0) == 0) len = (size_t)std::strtoul(line.c_str() + 15, nullptr, 10);
    }
    body.assign(len, '\0');
    return len == 0 || std::fread(&body[0], 1, len, stdin) == len;
}

void sendMessage(const Json& j) {
    std::string body = j.dump();
    std::string head = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    std::fwrite(head.data(), 1, head.size(), stdout);
    std::fwrite(body.data(), 1, body.size(), stdout);
    std::fflush(stdout);
}

// ======================================================================= dokumenty
namespace {

namespace fs = std::filesystem;

struct Doc {
    std::string uri, text;
    std::vector<std::string> lines;
};

std::map<std::string, Doc> docs;
std::string rootPath;

std::string uriToPath(const std::string& uri) {
    std::string p = uri;
    if (p.rfind("file://", 0) == 0) p = p.substr(7);
    std::string o;
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i] == '%' && i + 2 < p.size()) { o += (char)std::strtoul(p.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
        else o += p[i];
    }
#ifdef _WIN32
    if (o.size() > 2 && o[0] == '/' && o[2] == ':') o = o.substr(1);
#endif
    return o;
}

std::string pathToUri(const std::string& path) {
    std::string p = path;
    for (auto& c : p) if (c == '\\') c = '/';
    std::string o = "file://";
    if (!p.empty() && p[0] != '/') o += "/";
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : p) {
        if (std::isalnum(c) || std::strchr("/-_.~", c)) o += (char)c;
        else if (c == ':' ) o += "%3A";
        else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
    }
    return o;
}

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> v;
    std::string cur;
    for (char c : s) {
        if (c == '\n') { if (!cur.empty() && cur.back() == '\r') cur.pop_back(); v.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty() && cur.back() == '\r') cur.pop_back();
    v.push_back(cur);
    return v;
}

// kolumna w bajtach UTF-8 <-> jednostki UTF-16 (LSP)
int byteToUtf16(const std::string& line, size_t byteCol) {
    int u = 0;
    for (size_t i = 0; i < line.size() && i < byteCol;) {
        unsigned char c = (unsigned char)line[i];
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
        u += len == 4 ? 2 : 1;
        i += len;
    }
    return u;
}
size_t utf16ToByte(const std::string& line, int ucol) {
    size_t i = 0;
    int u = 0;
    while (i < line.size() && u < ucol) {
        unsigned char c = (unsigned char)line[i];
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
        u += len == 4 ? 2 : 1;
        i += len;
    }
    return i;
}

bool identChar(unsigned char c) { return std::isalnum(c) || c == '_' || c >= 0x80; }

std::string wordAt(const Doc& d, int line, int ucol, size_t* startByte = nullptr) {
    if (line < 0 || line >= (int)d.lines.size()) return "";
    const std::string& l = d.lines[line];
    size_t b = utf16ToByte(l, ucol);
    size_t s = b, e = b;
    while (s > 0 && identChar((unsigned char)l[s - 1])) s--;
    while (e < l.size() && identChar((unsigned char)l[e])) e++;
    if (startByte) *startByte = s;
    return l.substr(s, e - s);
}

Json pos(int line, int ch) { Json p = Json::obj(); p.set("line", line); p.set("character", ch); return p; }
Json range(int l1, int c1, int l2, int c2) { Json r = Json::obj(); r.set("start", pos(l1, c1)); r.set("end", pos(l2, c2)); return r; }

// ---------------------------------------------------------------- deklaracje
struct Decl {
    std::string name, kind, signature, doc, container, uri;
    int line = 0, col = 0;   // col w UTF-16
};

std::vector<Decl> scanDecls(const std::string& uri, const std::vector<std::string>& lines) {
    std::vector<Decl> out;
    std::vector<std::string> pending;
    std::vector<std::pair<int, std::string>> classes;   // (głębokość ciała, nazwa)
    int depth = 0;
    bool inTriple = false;
    for (size_t li = 0; li < lines.size(); li++) {
        const std::string& raw = lines[li];
        size_t a = raw.find_first_not_of(" \t");
        std::string t = a == std::string::npos ? "" : raw.substr(a);
        while (!classes.empty() && depth < classes.back().first) classes.pop_back();
        if (!inTriple) {
            if (t.rfind("##", 0) == 0) {
                std::string d = t.substr(2);
                if (!d.empty() && d[0] == ' ') d.erase(0, 1);
                pending.push_back(d);
            } else if (!t.empty() && t[0] != '@' && t[0] != '#') {
                std::string s = t;
                std::string mods;
                for (const char* m : {"pub", "public", "private", "protected", "static", "readonly", "async"}) {
                    size_t n = std::strlen(m);
                    if (s.compare(0, n, m) == 0 && s.size() > n && s[n] == ' ') { mods += std::string(m) + " "; s = s.substr(n + 1); }
                }
                std::string kind;
                for (const char* k : {"fun", "met", "con", "class", "struct", "record", "interface", "enum", "const", "type", "prop"}) {
                    size_t n = std::strlen(k);
                    if (s.compare(0, n, k) == 0 && (s.size() == n || !identChar((unsigned char)s[n]))) { kind = k; break; }
                }
                std::string name;
                size_t nameByte = 0;
                if (!kind.empty()) {
                    size_t p = kind.size();
                    if (kind == "con") name = "con";
                    else {
                        while (p < s.size() && s[p] == ' ') p++;
                        if ((kind == "fun" || kind == "met") && p < s.size() && s[p] == '(') {   // typ zwracany
                            int dd = 0;
                            for (; p < s.size(); p++) { if (s[p] == '(') dd++; else if (s[p] == ')' && --dd == 0) { p++; break; } }
                            while (p < s.size() && s[p] == ' ') p++;
                        }
                        size_t st = p;
                        while (p < s.size() && identChar((unsigned char)s[p])) p++;
                        name = s.substr(st, p - st);
                        nameByte = (raw.size() - s.size()) + st;
                        if (kind == "fun" && p + 1 < s.size() && s[p] == '.' && identChar((unsigned char)s[p + 1])) {   // fun str.krzycz()
                            size_t st2 = ++p;
                            while (p < s.size() && identChar((unsigned char)s[p])) p++;
                            name = s.substr(st2, p - st2);
                            nameByte = (raw.size() - s.size()) + st2;
                        }
                    }
                } else if (!classes.empty() && depth == classes.back().first) {
                    // pole klasy: nazwa: typ
                    size_t p = 0;
                    while (p < s.size() && identChar((unsigned char)s[p])) p++;
                    size_t q = p;
                    while (q < s.size() && s[q] == ' ') q++;
                    if (p > 0 && q < s.size() && s[q] == ':' && (q + 1 >= s.size() || s[q + 1] != '=')) {
                        kind = "field";
                        name = s.substr(0, p);
                        nameByte = raw.size() - s.size();
                    }
                }
                if (!kind.empty() && !name.empty()) {
                    Decl d;
                    d.name = name;
                    d.kind = kind;
                    std::string sig;
                    int par = 0;
                    for (char c : s) {
                        if (c == '(' || c == '[' || c == '<') par++;
                        else if (c == ')' || c == ']' || c == '>') par--;
                        if (par <= 0 && (c == '{' || c == ';')) break;
                        sig += c;
                    }
                    while (!sig.empty() && sig.back() == ' ') sig.pop_back();
                    d.signature = mods + sig;
                    for (auto& p : pending) d.doc += p + "\n";
                    d.container = classes.empty() ? "" : classes.back().second;
                    d.uri = uri;
                    d.line = (int)li;
                    d.col = byteToUtf16(raw, nameByte);
                    out.push_back(d);
                    if (kind == "class" || kind == "struct" || kind == "record" || kind == "interface" || kind == "enum")
                        classes.push_back({depth + 1, name});
                }
                pending.clear();
            } else if (t.empty()) {
                pending.clear();
            }
        }
        // głębokość nawiasów { } (bez tekstów i komentarzy)
        for (size_t i = 0; i < raw.size(); i++) {
            char c = raw[i];
            if (inTriple) {
                if (raw.compare(i, 3, "\"\"\"") == 0 || raw.compare(i, 3, "'''") == 0) { inTriple = false; i += 2; }
                continue;
            }
            if (c == '#') break;
            if (axIsTransposeQuote(raw, i)) continue;
            if (c == '"' || c == '\'') {
                if (raw.compare(i, 3, std::string(3, c)) == 0) { inTriple = true; i += 2; continue; }
                i++;
                while (i < raw.size() && raw[i] != c) { if (raw[i] == '\\') i++; i++; }
                continue;
            }
            if (c == '{') depth++;
            else if (c == '}') depth--;
        }
    }
    return out;
}

std::vector<std::string> workspaceFiles() {
    std::vector<std::string> out;
    if (rootPath.empty()) return out;
    out = collectAxFiles({rootPath}, false);
    if (out.size() > 2000) out.resize(2000);
    return out;
}

std::vector<Decl> allDecls(bool withWorkspace) {
    std::vector<Decl> all;
    std::set<std::string> seen;
    for (auto& kv : docs) {
        auto d = scanDecls(kv.first, kv.second.lines);
        all.insert(all.end(), d.begin(), d.end());
        seen.insert(uriToPath(kv.first));
    }
    if (withWorkspace) {
        for (auto& f : workspaceFiles()) {
            std::string norm = f;
            for (auto& c : norm) if (c == '\\') c = '/';
            bool open = false;
            for (auto& s : seen) { std::string n2 = s; for (auto& c : n2) if (c == '\\') c = '/'; if (n2 == norm) open = true; }
            if (open) continue;
            std::string src;
            if (!readAllFile(f, src)) continue;
            auto d = scanDecls(pathToUri(f), splitLines(src));
            all.insert(all.end(), d.begin(), d.end());
        }
    }
    return all;
}

// Wystąpienia identyfikatora (tokeny Ident, więc bez tekstów i komentarzy).
std::vector<std::pair<int, int>> occurrences(const Doc& d, const std::string& name) {
    std::vector<std::pair<int, int>> out;
    try {
        Lexer lx(d.text, d.uri);
        for (auto& t : lx.run()) {
            if ((t.type == Tok::Ident || (t.type == Tok::Keyword && t.text == name)) && t.text == name && t.line >= 1 &&
                t.line <= (int)d.lines.size()) {
                const std::string& l = d.lines[t.line - 1];
                // kolumna tokenu: col liczona od 1 w bajtach
                size_t b = (size_t)std::max(0, t.col - 1);
                if (l.compare(b, name.size(), name) != 0) {   // zabezpieczenie: szukamy w linii
                    size_t f = l.find(name);
                    if (f == std::string::npos) continue;
                    b = f;
                }
                out.push_back({t.line - 1, byteToUtf16(l, b)});
            }
        }
    } catch (...) {
        // błąd składni: wyszukiwanie tekstowe całych słów
        for (size_t li = 0; li < d.lines.size(); li++) {
            const std::string& l = d.lines[li];
            for (size_t p = 0; (p = l.find(name, p)) != std::string::npos; p += name.size()) {
                if ((p == 0 || !identChar((unsigned char)l[p - 1])) && (p + name.size() >= l.size() || !identChar((unsigned char)l[p + name.size()])))
                    out.push_back({(int)li, byteToUtf16(l, p)});
            }
        }
    }
    return out;
}

// kolumna liczona w znakach (lekser, od 1) -> jednostki UTF-16 (LSP, od 0)
int charColToUtf16(const std::string& l, int col) {
    int units = 0, c = 1;
    for (size_t p = 0; p < l.size() && c < col; c++) {
        unsigned char b = (unsigned char)l[p];
        size_t n = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
        units += n == 4 ? 2 : 1;
        p += n;
    }
    return units;
}

void publishDiagnostics(const Doc& d) {
    Json diags = Json::arr();
    try {
        for (auto& w : lintSource(d.text, uriToPath(d.uri))) {
            int line = std::max(0, w.line - 1);
            std::string l = line < (int)d.lines.size() ? d.lines[line] : "";
            int col = charColToUtf16(l, w.col);
            // zakres: od kolumny do końca słowa / wyrażenia (przybliżenie: do końca identyfikatora albo 1 znak)
            size_t bp = 0;
            for (int c = 1; c < w.col && bp < l.size(); c++) { bp++; while (bp < l.size() && ((unsigned char)l[bp] & 0xC0) == 0x80) bp++; }
            size_t be = bp;
            while (be < l.size() && (identChar((unsigned char)l[be]) || (unsigned char)l[be] >= 0x80)) be++;
            int end = be > bp ? byteToUtf16(l, be) : col + 1;
            Json dg = Json::obj();
            dg.set("range", range(line, col, line, end));
            const bool error = w.code[0] != 'L';
            dg.set("severity", error ? 1 : 2);
            dg.set("source", error ? "axiom check" : "axiom lint");
            dg.set("code", w.code);
            dg.set("message", w.msg);
            diags.push(dg);
        }
    } catch (SyntaxError& se) {
        int line = std::max(0, se.line - 1);
        std::string l = line < (int)d.lines.size() ? d.lines[line] : "";
        int col = byteToUtf16(l, (size_t)std::max(0, se.col - 1));
        Json dg = Json::obj();
        dg.set("range", range(line, col, line, std::max(col + 1, byteToUtf16(l, l.size()))));
        dg.set("severity", 1);
        dg.set("source", "axiom");
        dg.set("message", tr(se.what()));
        diags.push(dg);
    } catch (...) {
    }
    Json params = Json::obj();
    params.set("uri", d.uri);
    params.set("diagnostics", diags);
    Json msg = Json::obj();
    msg.set("jsonrpc", "2.0");
    msg.set("method", "textDocument/publishDiagnostics");
    msg.set("params", params);
    sendMessage(msg);
}

int symbolKind(const std::string& k) {
    if (k == "class" || k == "struct" || k == "record") return 5;
    if (k == "interface") return 11;
    if (k == "enum") return 10;
    if (k == "met") return 6;
    if (k == "con") return 9;
    if (k == "fun") return 12;
    if (k == "const") return 14;
    if (k == "prop") return 7;
    if (k == "field") return 8;
    return 13;
}

const char* kKeywordsLsp[] = {
    "fun", "met", "con", "class", "struct", "interface", "enum", "return", "if", "elif", "else", "while", "for", "in",
    "to", "step", "break", "continue", "match", "case", "try", "except", "finally", "raise", "import", "from", "as",
    "with", "defer", "const", "true", "false", "none", "and", "or", "not", "is", "lambda", "this", "super", "async",
    "await", "spawn", "parallel", "yield", "global", "nonlocal", "type", "select", "where", "orderby", "group", "by",
    "join", "on", "equals", "into", "let", "test", "xor", "static", "private", "protected", "public", "readonly", "prop",
    "get", "set", "value", "mut", "move", "needs", nullptr};

Json handle(const std::string& method, const Json& params, bool& shutdown) {
    if (method == "initialize") {
        std::string root = params["rootUri"].str();
        if (!root.empty()) rootPath = uriToPath(root);
        else if (!params["rootPath"].str().empty()) rootPath = params["rootPath"].str();
        Json caps = Json::obj();
        caps.set("textDocumentSync", 1);
        Json comp = Json::obj();
        comp.set("triggerCharacters", Json::arr().push(".").push("@"));
        caps.set("completionProvider", comp);
        caps.set("hoverProvider", true);
        caps.set("definitionProvider", true);
        caps.set("referencesProvider", true);
        caps.set("documentSymbolProvider", true);
        caps.set("workspaceSymbolProvider", true);
        caps.set("documentFormattingProvider", true);
        caps.set("renameProvider", true);
        Json res = Json::obj();
        res.set("capabilities", caps);
        Json info = Json::obj();
        info.set("name", "axiom-lsp");
        info.set("version", "0.2.0");
        res.set("serverInfo", info);
        return res;
    }
    if (method == "shutdown") { shutdown = true; return Json(); }
    const Json& td = params["textDocument"];
    std::string uri = td["uri"].str();
    if (method == "textDocument/didOpen" || method == "textDocument/didChange") {
        Doc& d = docs[uri];
        d.uri = uri;
        if (method == "textDocument/didOpen") d.text = td["text"].str();
        else {
            const Json& ch = params["contentChanges"];
            if (ch.t == Json::T::Arr && !ch.a.empty()) d.text = ch.a.back()["text"].str();
        }
        d.lines = splitLines(d.text);
        publishDiagnostics(d);
        return Json();
    }
    if (method == "textDocument/didClose") {
        docs.erase(uri);
        Json params2 = Json::obj();
        params2.set("uri", uri);
        params2.set("diagnostics", Json::arr());
        Json msg = Json::obj();
        msg.set("jsonrpc", "2.0");
        msg.set("method", "textDocument/publishDiagnostics");
        msg.set("params", params2);
        sendMessage(msg);
        return Json();
    }
    auto it = docs.find(uri);
    int line = (int)params["position"]["line"].num(), ch = (int)params["position"]["character"].num();
    if (method == "textDocument/completion") {
        Json items = Json::arr();
        if (it == docs.end()) return items;
        const Doc& d = it->second;
        std::set<std::string> seen;
        auto add = [&](const std::string& label, int kind, const std::string& detail, const std::string& doc) {
            if (label.empty() || !seen.insert(label).second) return;
            Json c = Json::obj();
            c.set("label", label);
            c.set("kind", kind);
            if (!detail.empty()) c.set("detail", detail);
            if (!doc.empty()) c.set("documentation", doc);
            items.push(c);
        };
        std::string l = line < (int)d.lines.size() ? d.lines[line] : "";
        size_t b = utf16ToByte(l, ch);
        size_t s = b;
        while (s > 0 && identChar((unsigned char)l[s - 1])) s--;
        bool member = s > 0 && l[s - 1] == '.';
        auto decls = allDecls(false);
        if (member) {
            for (auto& dc : decls)
                if (!dc.container.empty() && dc.kind != "con")
                    add(dc.name, dc.kind == "field" ? 5 : dc.kind == "prop" ? 10 : 2, dc.signature, dc.doc);
            for (const char* m : {"append", "extend", "insert", "pop", "remove", "sort", "index", "count", "clear", "copy",
                                  "keys", "values", "items", "get", "update", "add", "discard", "split", "join", "strip",
                                  "lower", "upper", "replace", "startswith", "endswith", "find", "format", "encode", "decode",
                                  "where", "select", "order_by", "then_by", "group_by", "to_list", "to_dict", "first",
                                  "last", "sum", "min", "max", "average", "any", "all", "take", "skip", "distinct", "count",
                                  "aggregate", "zip", "par", "real", "imag", "conj", "hex"})
                add(m, 2, "", "");
        } else {
            for (auto& dc : decls)
                if (dc.container.empty() || dc.kind == "field" || dc.kind == "met" || dc.kind == "prop")
                    add(dc.name, symbolKind(dc.kind) == 12 ? 3 : symbolKind(dc.kind) == 5 ? 7 : symbolKind(dc.kind) == 6 ? 2 : 6,
                        dc.signature, dc.doc);
            for (int k = 0; kKeywordsLsp[k]; k++) add(kKeywordsLsp[k], 14, "", "");
            if (g_interp)
                for (auto& v : g_interp->builtins->vars) add(nameOf(v.name), 3, "builtin", "");
            // zmienne z dokumentu (identyfikatory przed '=')
            try {
                Lexer lx(d.text, uri);
                auto toks = lx.run();
                for (size_t i = 0; i + 1 < toks.size(); i++)
                    if (toks[i].type == Tok::Ident && toks[i + 1].type == Tok::Op && (toks[i + 1].text == "=" || toks[i + 1].text == ":"))
                        add(toks[i].text, 6, "", "");
            } catch (...) {
            }
        }
        return items;
    }
    if (method == "textDocument/hover" || method == "textDocument/definition") {
        if (it == docs.end()) return Json();
        std::string w = wordAt(it->second, line, ch);
        if (w.empty()) return Json();
        auto decls = allDecls(method == "textDocument/definition");
        // preferujemy deklaracje z bieżącego dokumentu
        std::stable_sort(decls.begin(), decls.end(), [&](const Decl& a, const Decl& b) { return (a.uri == uri) > (b.uri == uri); });
        if (method == "textDocument/definition") {
            Json locs = Json::arr();
            for (auto& dc : decls) {
                if (dc.name != w) continue;
                Json loc = Json::obj();
                loc.set("uri", dc.uri);
                loc.set("range", range(dc.line, dc.col, dc.line, dc.col + byteToUtf16(dc.name, dc.name.size())));
                locs.push(loc);
            }
            return locs;
        }
        for (auto& dc : decls) {
            if (dc.name != w) continue;
            std::string md = "```axiom\n" + dc.signature + "\n```";
            if (!dc.container.empty()) md += "\n*" + std::string(L("w ", "in ")) + dc.container + "*";
            if (!dc.doc.empty()) md += "\n\n" + dc.doc;
            Json h = Json::obj();
            Json c = Json::obj();
            c.set("kind", "markdown");
            c.set("value", md);
            h.set("contents", c);
            return h;
        }
        return Json();
    }
    if (method == "textDocument/references" || method == "textDocument/rename") {
        if (it == docs.end()) return Json();
        std::string w = wordAt(it->second, line, ch);
        if (w.empty()) return Json();
        std::string newName = params["newName"].str();
        Json locs = Json::arr();
        Json changes = Json::obj();
        for (auto& kv : docs) {
            Json edits = Json::arr();
            for (auto& oc : occurrences(kv.second, w)) {
                Json r = range(oc.first, oc.second, oc.first, oc.second + byteToUtf16(w, w.size()));
                if (method == "textDocument/references") {
                    Json loc = Json::obj();
                    loc.set("uri", kv.first);
                    loc.set("range", r);
                    locs.push(loc);
                } else {
                    Json e = Json::obj();
                    e.set("range", r);
                    e.set("newText", newName);
                    edits.push(e);
                }
            }
            if (!edits.a.empty()) changes.set(kv.first, edits);
        }
        if (method == "textDocument/references") return locs;
        Json we = Json::obj();
        we.set("changes", changes);
        return we;
    }
    if (method == "textDocument/documentSymbol") {
        Json syms = Json::arr();
        if (it == docs.end()) return syms;
        for (auto& dc : scanDecls(uri, it->second.lines)) {
            Json s = Json::obj();
            s.set("name", dc.name);
            s.set("kind", symbolKind(dc.kind));
            s.set("detail", dc.signature);
            Json loc = Json::obj();
            loc.set("uri", uri);
            loc.set("range", range(dc.line, 0, dc.line, byteToUtf16(it->second.lines[dc.line], it->second.lines[dc.line].size())));
            s.set("location", loc);
            if (!dc.container.empty()) s.set("containerName", dc.container);
            syms.push(s);
        }
        return syms;
    }
    if (method == "workspace/symbol") {
        std::string q = params["query"].str();
        Json syms = Json::arr();
        for (auto& dc : allDecls(true)) {
            if (!q.empty() && dc.name.find(q) == std::string::npos) continue;
            Json s = Json::obj();
            s.set("name", dc.name);
            s.set("kind", symbolKind(dc.kind));
            Json loc = Json::obj();
            loc.set("uri", dc.uri);
            loc.set("range", range(dc.line, dc.col, dc.line, dc.col + (int)dc.name.size()));
            s.set("location", loc);
            if (!dc.container.empty()) s.set("containerName", dc.container);
            syms.push(s);
            if (syms.a.size() >= 500) break;
        }
        return syms;
    }
    if (method == "textDocument/formatting") {
        Json edits = Json::arr();
        if (it == docs.end()) return edits;
        std::string f = formatSource(it->second.text);
        if (f == it->second.text) return edits;
        Json e = Json::obj();
        e.set("range", range(0, 0, (int)it->second.lines.size() + 1, 0));
        e.set("newText", f);
        edits.push(e);
        return edits;
    }
    return Json();
}

} // namespace

int runLanguageServer() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    bool shutdown = false;
    std::string body;
    while (readMessage(body)) {
        Json msg = Json::parse(body);
        std::string method = msg["method"].str();
        const Json& id = msg["id"];
        if (method == "exit") return shutdown ? 0 : 1;
        Json result;
        bool failed = false;
        std::string err;
        try {
            result = handle(method, msg["params"], shutdown);
        } catch (std::exception& e) {
            failed = true;
            err = e.what();
        } catch (...) {
            failed = true;
            err = "internal error";
        }
        if (id.isNull()) continue;   // powiadomienie
        Json resp = Json::obj();
        resp.set("jsonrpc", "2.0");
        resp.set("id", id);
        if (failed) {
            Json e = Json::obj();
            e.set("code", -32603);
            e.set("message", err);
            resp.set("error", e);
        } else resp.set("result", result);
        sendMessage(resp);
    }
    return 0;
}

} // namespace ax
