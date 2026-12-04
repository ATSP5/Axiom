#include "lexer.h"
#include "value.h"
#include <unordered_set>
#include <cstring>
#include <cmath>

namespace ax {

static const std::unordered_set<std::string> kKeywords = {
    "and", "as", "async", "await", "break", "case", "catch", "class", "con", "const", "continue",
    "def", "defer", "do", "elif", "else", "enum", "except", "extern", "false", "finally",
    "for", "from", "fun", "global", "if", "import", "in", "interface", "is", "lambda", "match",
    "met", "nonlocal", "none", "not", "or", "parallel", "pass", "pub", "raise", "return", "spawn",
    "struct", "this", "true", "try", "unsafe", "while", "with", "xor", "yield",
    "True", "False", "None"
};

bool isKeyword(const std::string& s) { return kKeywords.count(s) > 0; }

// Operatory posortowane od najdłuższego.
static const char* kOps[] = {
    "**=", "//=", "<<=", ">>=", "..=", "...",
    "**", "//", "<<", ">>", "==", "!=", "<=", ">=", "+=", "-=", "*=", "/=", "%=", "@=", "&=",
    "|=", "^=", "->", "=>", ":=", "?.", "??", "..", ".*", "./", ".^",
    "+", "-", "*", "/", "%", "@", "&", "|", "^", "~", "<", ">", "=", ".", ",", ":", ";", "?",
    "(", ")", "[", "]", "{", "}", "!", nullptr
};

Lexer::Lexer(const std::string& s, std::string f, int lineOffset, int cOff)
    : src(s), file(std::move(f)), line(1 + lineOffset), colOffset(cOff) { col = 1 + colOffset; }

void Lexer::adv(size_t n) {
    for (size_t k = 0; k < n && p < src.size(); k++) {
        if (src[p] == '\n') { line++; col = 1; }
        else if ((src[p] & 0xC0) != 0x80) col++;
        p++;
    }
}

void Lexer::fail(const std::string& msg) { throw SyntaxError(msg, file, line, col); }

// Nowa linia jest zwykłym białym znakiem — instrukcję kończy ';' (jak w C#).
void Lexer::skipSpaceAndComments() {
    for (;;) {
        char c = cur();
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\n') { adv(); continue; }
        if (c == '\\' && (at(1) == '\n' || (at(1) == '\r' && at(2) == '\n')))
            fail("znak '\\' na końcu linii jest niedozwolony — instrukcja kończy się dopiero na ';'");
        if (c == '#') { while (cur() && cur() != '\n') adv(); continue; }
        if (c == '/' && at(1) == '*') {
            int depth = 0;
            int sl = line, sc = col;
            do {
                if (cur() == '/' && at(1) == '*') { depth++; adv(2); }
                else if (cur() == '*' && at(1) == '/') { depth--; adv(2); }
                else if (!cur()) throw SyntaxError("niezamknięty komentarz /* */", file, sl, sc);
                else adv();
            } while (depth > 0);
            continue;
        }
        break;
    }
}

static bool identStart(unsigned char c) { return std::isalpha(c) || c == '_' || c >= 0x80; }
static bool identChar(unsigned char c) { return std::isalnum(c) || c == '_' || c >= 0x80; }

void Lexer::lexNumber(Token& t) {
    std::string digits;
    bool isFloat = false;
    int base = 10;
    if (cur() == '0' && (at(1) == 'x' || at(1) == 'X')) { base = 16; adv(2); }
    else if (cur() == '0' && (at(1) == 'o' || at(1) == 'O')) { base = 8; adv(2); }
    else if (cur() == '0' && (at(1) == 'b' || at(1) == 'B')) { base = 2; adv(2); }
    auto isDig = [&](char c) {
        if (base == 16) return (bool)std::isxdigit((unsigned char)c);
        if (base == 8) return c >= '0' && c <= '7';
        if (base == 2) return c == '0' || c == '1';
        return (bool)std::isdigit((unsigned char)c);
    };
    while (isDig(cur()) || cur() == '_') { if (cur() != '_') digits += cur(); adv(); }
    if (base == 10) {
        // kropka dziesiętna — ale nie zakres `1..5` ani wywołanie metody `1.abs()`
        if (cur() == '.' && at(1) != '.' && std::isdigit((unsigned char)at(1))) {
            isFloat = true; digits += '.'; adv();
            while (std::isdigit((unsigned char)cur()) || cur() == '_') { if (cur() != '_') digits += cur(); adv(); }
        }
        if ((cur() == 'e' || cur() == 'E') &&
            (std::isdigit((unsigned char)at(1)) || ((at(1) == '+' || at(1) == '-') && std::isdigit((unsigned char)at(2))))) {
            isFloat = true; digits += 'e'; adv();
            if (cur() == '+' || cur() == '-') { digits += cur(); adv(); }
            while (std::isdigit((unsigned char)cur())) { digits += cur(); adv(); }
        }
    }
    if (digits.empty()) fail("niepoprawny literał liczbowy");
    t.base = base;
    // sufiks typu
    if (identStart((unsigned char)cur())) {
        std::string suf;
        while (identChar((unsigned char)cur())) { suf += cur(); adv(); }
        static const std::unordered_set<std::string> ok = {
            "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f16", "bf16", "f32", "f64", "usize", "isize"
        };
        if (suf == "i" || suf == "j") {               // liczba urojona: 4i, 2.5j
            t.suffix = "i";
            isFloat = true;
            goto done_suffix;
        }
        if (!ok.count(suf)) fail("nieznany sufiks literału '" + suf + "'");
        t.suffix = suf;
        if (suf[0] == 'f' || suf[0] == 'b') isFloat = true;
    }
done_suffix:
    if (isFloat) {
        t.type = Tok::Float;
        t.fval = std::strtod(digits.c_str(), nullptr);
    } else {
        t.type = Tok::Int;
        errno = 0;
        unsigned long long v = std::strtoull(digits.c_str(), nullptr, base);
        if (errno == ERANGE || v > (unsigned long long)INT64_MAX) {
            if (t.suffix.empty()) { t.suffix = "big"; t.text = digits; t.ival = 0; return; }   // int dowolnej precyzji
            fail("literał całkowity poza zakresem i64");
        }
        t.ival = (int64_t)v;
    }
}

static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void Lexer::lexString(Token& t, char q, bool raw, bool fstr, bool bytes) {
    bool triple = cur() == q && at(1) == q && at(2) == q;
    adv(triple ? 3 : 1);
    std::string s;
    int braceDepth = 0;
    for (;;) {
        char c = cur();
        if (!c) fail("niezamknięty literał tekstowy");
        if (!triple && c == '\n') fail("niezamknięty literał tekstowy (koniec linii)");
        if (fstr && braceDepth > 0) {
            // wnętrze wyrażenia w f-stringu — kopiujemy surowo, z obsługą zagnieżdżonych cudzysłowów
            if (c == '{') braceDepth++;
            else if (c == '}') braceDepth--;
            else if ((c == '"' || c == '\'') && c != q) {
                char iq = c; s += c; adv();
                while (cur() && cur() != iq) { s += cur(); adv(); }
                if (!cur()) fail("niezamknięty literał w f-stringu");
            } else if (c == q && !triple) fail("cudzysłów zamykający wewnątrz wyrażenia f-stringu");
            s += c; adv();
            continue;
        }
        if (triple ? (c == q && at(1) == q && at(2) == q) : c == q) { adv(triple ? 3 : 1); break; }
        if (fstr && c == '{') {
            if (at(1) == '{') { s += "{{"; adv(2); continue; }
            braceDepth = 1; s += c; adv(); continue;
        }
        if (fstr && c == '}') {
            if (at(1) == '}') { s += "}}"; adv(2); continue; }
            fail("pojedynczy '}' w f-stringu (użyj '}}')");
        }
        if (c == '\\' && !raw) {
            adv();
            char e = cur();
            switch (e) {
                case 'n': s += '\n'; adv(); break;
                case 't': s += '\t'; adv(); break;
                case 'r': s += '\r'; adv(); break;
                case '0': s += '\0'; adv(); break;
                case '\\': s += '\\'; adv(); break;
                case '\'': s += '\''; adv(); break;
                case '"': s += '"'; adv(); break;
                case '{': s += fstr ? "{{" : "{"; adv(); break;
                case '}': s += fstr ? "}}" : "}"; adv(); break;
                case '\n': adv(); break;  // kontynuacja w literale
                case 'x': case 'u': case 'U': {
                    int n = e == 'x' ? 2 : e == 'u' ? 4 : 8;
                    adv();
                    uint32_t cp = 0;
                    for (int k = 0; k < n; k++) {
                        int h = hexVal(cur());
                        if (h < 0) fail("niepoprawna sekwencja \\" + std::string(1, e));
                        cp = cp * 16 + h; adv();
                    }
                    if (bytes) {
                        if (e != 'x') fail("w literale bajtowym dozwolone są tylko sekwencje \\xHH");
                        s += (char)cp;
                    } else utf8Append(s, cp);
                    break;
                }
                default: s += '\\'; break;
            }
            continue;
        }
        if (raw && fstr && c == '\\') { s += c; adv(); continue; }
        if (bytes && (unsigned char)c >= 0x80) fail("literał bajtowy b\"...\" może zawierać tylko znaki ASCII (inne bajty zapisz jako \\xHH)");
        s += c; adv();
    }
    t.type = fstr ? Tok::FString : Tok::String;
    if (bytes) t.suffix = "b";
    t.text = std::move(s);
}

std::vector<Token> Lexer::run() {
    out.clear();
    bool first = true;
    for (;;) {
        size_t before = p;
        skipSpaceAndComments();
        bool space = p != before || first;
        first = false;
        Token t; t.line = line; t.col = col; t.spaceBefore = space;
        char c = cur();
        if (!c) {
            if (!nest.empty()) fail(std::string("niezamknięty nawias '") + nest.back() + "'");
            t.type = Tok::End; out.push_back(t); break;
        }
        // A' — transpozycja (jak w MATLAB-ie): apostrof tuż po nazwie, ')' ']' liczbie albo innym apostrofie
        if (c == '\'' && !space && !out.empty()) {
            const Token& pv = out.back();
            bool post = pv.type == Tok::Ident || pv.type == Tok::Int || pv.type == Tok::Float ||
                        (pv.type == Tok::Op && (pv.text == ")" || pv.text == "]" || pv.text == "'"));
            if (post) { t.type = Tok::Op; t.text = "'"; adv(); out.push_back(t); continue; }
        }
        // A \ b — rozwiązanie układu (mldivide)
        if (c == '\\') { t.type = Tok::Op; t.text = "\\"; adv(); out.push_back(t); continue; }
        // literały tekstowe z prefiksami
        {
            size_t k = 0; bool raw = false, fstr = false, bytes = false;
            while (k < 3) {
                char pc = at(k);
                if (pc == 'r' || pc == 'R') { if (raw) break; raw = true; k++; }
                else if (pc == 'f' || pc == 'F') { if (fstr) break; fstr = true; k++; }
                else if (pc == 'b' || pc == 'B') { if (bytes) break; bytes = true; k++; }
                else break;
            }
            char qc = at(k);
            if (k == 0 && c == '$' && (at(1) == '"' || at(1) == '\'')) { fstr = true; k = 1; qc = at(1); }   // $"..." jak w C#
            if ((qc == '"' || qc == '\'') && !(fstr && bytes)) {
                adv(k);
                lexString(t, qc, raw, fstr, bytes);
                out.push_back(t);
                continue;
            }
        }
        if (std::isdigit((unsigned char)c) || (c == '.' && std::isdigit((unsigned char)at(1)) &&
                                               !(out.size() && out.back().type == Tok::Op && out.back().text == ".."))) {
            lexNumber(t);
            out.push_back(t);
            continue;
        }
        if (identStart((unsigned char)c)) {
            std::string id;
            while (identChar((unsigned char)cur())) { id += cur(); adv(); }
            if (id == "True") id = "true";
            else if (id == "False") id = "false";
            else if (id == "None") id = "none";
            t.type = isKeyword(id) ? Tok::Keyword : Tok::Ident;
            t.text = id;
            out.push_back(t);
            continue;
        }
        bool matched = false;
        for (int k = 0; kOps[k]; k++) {
            size_t n = std::strlen(kOps[k]);
            if (src.compare(p, n, kOps[k]) == 0) {
                t.type = Tok::Op; t.text = kOps[k];
                adv(n);
                matched = true;
                break;
            }
        }
        if (!matched) fail(std::string("nieoczekiwany znak '") + c + "'");
        const std::string& op = t.text;
        if (op == "(" || op == "[" || op == "{") nest.push_back(op[0]);
        else if (op == ")" || op == "]" || op == "}") {
            char open = op == ")" ? '(' : op == "]" ? '[' : '{';
            if (nest.empty() || nest.back() != open) fail("niedopasowany nawias '" + op + "'");
            nest.pop_back();
        }
        out.push_back(t);
    }
    return std::move(out);
}

} // namespace ax
