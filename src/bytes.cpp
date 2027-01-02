// Axiom — typ bytes: literały b"...", bytes(...), str.encode / bytes.decode (utf-8, utf-16, ascii,
// latin-1, cp1250, cp1252), indeksowanie (int 0..255), wycinki, +, *, in, hex / fromhex, pliki w trybie binarnym.
#include "interp.h"
#include <cstdio>
#include <cctype>
#include <cstring>

namespace ax {

Value mkBytes(std::string d) { return Value::obj(makeObj<BytesObj>(std::move(d))); }

std::string bytesRepr(const std::string& d) {
    bool dq = d.find('\'') != std::string::npos && d.find('"') == std::string::npos;
    char q = dq ? '"' : '\'';
    std::string o = "b";
    o += q;
    static const char* hex = "0123456789abcdef";
    for (unsigned char c : d) {
        if (c == '\\') o += "\\\\";
        else if (c == (unsigned char)q) { o += '\\'; o += (char)c; }
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else if (c < 32 || c >= 127) { o += "\\x"; o += hex[c >> 4]; o += hex[c & 15]; }
        else o += (char)c;
    }
    o += q;
    return o;
}

// ---------------------------------------------------------------- kodowania
static const uint16_t kCp1250[128] = {
    0x20AC, 0, 0x201A, 0, 0x201E, 0x2026, 0x2020, 0x2021, 0, 0x2030, 0x0160, 0x2039, 0x015A, 0x0164, 0x017D, 0x0179,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0, 0x2122, 0x0161, 0x203A, 0x015B, 0x0165, 0x017E, 0x017A,
    0x00A0, 0x02C7, 0x02D8, 0x0141, 0x00A4, 0x0104, 0x00A6, 0x00A7, 0x00A8, 0x00A9, 0x015E, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x017B,
    0x00B0, 0x00B1, 0x02DB, 0x0142, 0x00B4, 0x00B5, 0x00B6, 0x00B7, 0x00B8, 0x0105, 0x015F, 0x00BB, 0x013D, 0x02DD, 0x013E, 0x017C,
    0x0154, 0x00C1, 0x00C2, 0x0102, 0x00C4, 0x0139, 0x0106, 0x00C7, 0x010C, 0x00C9, 0x0118, 0x00CB, 0x011A, 0x00CD, 0x00CE, 0x010E,
    0x0110, 0x0143, 0x0147, 0x00D3, 0x00D4, 0x0150, 0x00D6, 0x00D7, 0x0158, 0x016E, 0x00DA, 0x0170, 0x00DC, 0x00DD, 0x0162, 0x00DF,
    0x0155, 0x00E1, 0x00E2, 0x0103, 0x00E4, 0x013A, 0x0107, 0x00E7, 0x010D, 0x00E9, 0x0119, 0x00EB, 0x011B, 0x00ED, 0x00EE, 0x010F,
    0x0111, 0x0144, 0x0148, 0x00F3, 0x00F4, 0x0151, 0x00F6, 0x00F7, 0x0159, 0x016F, 0x00FA, 0x0171, 0x00FC, 0x00FD, 0x0163, 0x02D9,
};

// cp1252 różni się od latin-1 tylko bajtami 0x80..0x9F
static const uint16_t kCp1252[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178,
};
// znak dla bajtu c >= 128 (0: bajt nieprzypisany)
static uint16_t codePageChar(const std::string& enc, int c) {
    if (enc == "cp1250") return kCp1250[c - 128];
    return c < 160 ? kCp1252[c - 128] : (uint16_t)c;
}

static std::string normEnc(std::string e) {
    std::string o;
    for (char c : e) if (c != '-' && c != '_' && c != ' ') o += (char)std::tolower((unsigned char)c);
    if (o == "utf8" || o == "u8") return "utf8";
    if (o == "utf16" || o == "utf16le" || o == "utf16be") return o;
    if (o == "ascii" || o == "usascii") return "ascii";
    if (o == "latin1" || o == "iso88591" || o == "l1") return "latin1";
    if (o == "cp1250" || o == "windows1250") return "cp1250";
    if (o == "cp1252" || o == "windows1252") return "cp1252";
    return "";
}

static void errorsArg(Interp& I, const Args& a, size_t idx, std::string& errors) {
    if (a.pos.size() > idx) errors = argStr(I, a, idx, "errors");
    else if (const Value* v = a.getKw(intern("errors"))) errors = I.str(*v);
}

static std::string encodeText(Interp& I, const std::string& s, const std::string& encName, const std::string& errors) {
    std::string enc = normEnc(encName);
    if (enc.empty()) I.raise("LookupError", "nieznane kodowanie '" + encName + "'");
    if (enc == "utf8") return s;
    auto cps = utf8Decode(s);
    std::string out;
    auto bad = [&](uint32_t cp, size_t pos) {
        if (errors == "ignore") return;
        if (errors == "replace") { out += '?'; return; }
        I.raise("UnicodeEncodeError", "kodowanie '" + encName + "' nie obsługuje znaku U+" + [&] {
            char b[16]; std::snprintf(b, sizeof b, "%04X", cp); return std::string(b); }() + " (pozycja " + std::to_string(pos) + ")");
    };
    if (enc == "utf16" || enc == "utf16le" || enc == "utf16be") {
        bool be = enc == "utf16be";
        auto put = [&](uint16_t u) { if (be) { out += (char)(u >> 8); out += (char)(u & 255); } else { out += (char)(u & 255); out += (char)(u >> 8); } };
        if (enc == "utf16") put(0xFEFF);   // BOM jak w Pythonie
        for (uint32_t cp : cps) {
            if (cp >= 0x10000) { cp -= 0x10000; put((uint16_t)(0xD800 + (cp >> 10))); put((uint16_t)(0xDC00 + (cp & 0x3FF))); }
            else put((uint16_t)cp);
        }
        return out;
    }
    for (size_t i = 0; i < cps.size(); i++) {
        uint32_t cp = cps[i];
        if (cp < 128) { out += (char)cp; continue; }
        if (enc == "ascii") { bad(cp, i); continue; }
        if (enc == "latin1") { if (cp < 256) out += (char)cp; else bad(cp, i); continue; }
        int found = -1;
        for (int k = 0; k < 128; k++) if (codePageChar(enc, k + 128) == cp) { found = k; break; }
        if (found >= 0) out += (char)(128 + found);
        else bad(cp, i);
    }
    return out;
}

static std::string decodeBytes(Interp& I, const std::string& d, const std::string& encName, const std::string& errors) {
    std::string enc = normEnc(encName);
    if (enc.empty()) I.raise("LookupError", "nieznane kodowanie '" + encName + "'");
    std::string out;
    auto bad = [&](size_t pos) {
        if (errors == "ignore") return;
        if (errors == "replace") { utf8Append(out, 0xFFFD); return; }
        char b[8];
        std::snprintf(b, sizeof b, "%02x", (unsigned char)d[pos]);
        I.raise("UnicodeDecodeError", "nie można zdekodować bajtu 0x" + std::string(b) + " (pozycja " + std::to_string(pos) +
                                      ") w kodowaniu '" + encName + "'");
    };
    if (enc == "utf8") {
        size_t i = 0, n = d.size();
        if (n >= 3 && (unsigned char)d[0] == 0xEF && (unsigned char)d[1] == 0xBB && (unsigned char)d[2] == 0xBF && encName.find("sig") != std::string::npos) i = 3;
        while (i < n) {
            unsigned char c = (unsigned char)d[i];
            int extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
            if (extra < 0 || i + extra >= n + (extra ? 0 : 1)) { bad(i); i++; continue; }
            uint32_t cp = extra == 0 ? c : extra == 1 ? (c & 31) : extra == 2 ? (c & 15) : (c & 7);
            bool ok = true;
            for (int k = 1; k <= extra; k++) {
                if (i + k >= n || ((unsigned char)d[i + k] >> 6) != 2) { ok = false; break; }
                cp = (cp << 6) | ((unsigned char)d[i + k] & 63);
            }
            if (!ok) { bad(i); i++; continue; }
            utf8Append(out, cp);
            i += extra + 1;
        }
        return out;
    }
    if (enc == "utf16" || enc == "utf16le" || enc == "utf16be") {
        bool be = enc == "utf16be";
        size_t i = 0;
        if (enc == "utf16" && d.size() >= 2) {
            if ((unsigned char)d[0] == 0xFF && (unsigned char)d[1] == 0xFE) i = 2;
            else if ((unsigned char)d[0] == 0xFE && (unsigned char)d[1] == 0xFF) { be = true; i = 2; }
        }
        auto get = [&](size_t k) -> uint16_t {
            unsigned char a0 = (unsigned char)d[k], a1 = (unsigned char)d[k + 1];
            return be ? (uint16_t)((a0 << 8) | a1) : (uint16_t)((a1 << 8) | a0);
        };
        for (; i + 1 < d.size(); i += 2) {
            uint16_t u = get(i);
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < d.size()) {
                uint16_t l = get(i + 2);
                utf8Append(out, 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00));
                i += 2;
            } else utf8Append(out, u);
        }
        if (d.size() % 2) bad(d.size() - 1);
        return out;
    }
    for (size_t i = 0; i < d.size(); i++) {
        unsigned char c = (unsigned char)d[i];
        if (c < 128) { out += (char)c; continue; }
        if (enc == "ascii") { bad(i); continue; }
        if (enc == "latin1") { utf8Append(out, c); continue; }
        uint16_t cp = codePageChar(enc, c);
        if (cp) utf8Append(out, cp); else bad(i);
    }
    return out;
}

// ---------------------------------------------------------------- konstruktor i metody
static const std::string& B(const Value& v) { return as<BytesObj>(v)->data; }

static std::string encArg(Interp& I, const Args& a, size_t idx, const char* fn) {
    if (a.pos.size() > idx) return argStr(I, a, idx, fn);
    if (const Value* v = a.getKw(intern("encoding"))) return I.str(*v);
    return "utf-8";
}

static Value ctorBytes(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 3, "bytes");
    if (a.pos.empty()) return mkBytes("");
    const Value& v = a.pos[0];
    if (isKind(v, Kind::Bytes)) return mkBytes(B(v));
    if (isKind(v, Kind::Str)) {
        if (a.pos.size() < 2 && !a.getKw(intern("encoding"))) I.raise("TypeError", "bytes(str) wymaga kodowania, np. bytes(s, \"utf-8\")");
        std::string errors = "strict";
        errorsArg(I, a, 2, errors);
        return mkBytes(encodeText(I, as<StrObj>(v)->s, encArg(I, a, 1, "bytes"), errors));
    }
    if (v.isInt()) {
        if (v.i < 0) I.raise("ValueError", "bytes(n): n nie może być ujemne");
        return mkBytes(std::string((size_t)v.i, '\0'));
    }
    std::string out;
    I.iterate(v, [&](const Value& x) {
        if (!x.isInt() || x.i < 0 || x.i > 255) I.raise("ValueError", "bytes(): elementy muszą być liczbami 0..255");
        out += (char)x.i;
        return true;
    });
    return mkBytes(out);
}

static Value bytesFromhex(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "fromhex");
    const std::string& s = argStr(I, a, 0, "fromhex");
    std::string out;
    int hi = -1;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == ' ') { if (hi >= 0) I.raise("ValueError", "fromhex(): niepełny bajt"); continue; }
        int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (v < 0) I.raise("ValueError", "fromhex(): niepoprawny znak na pozycji " + std::to_string(i));
        if (hi < 0) hi = v;
        else { out += (char)(hi * 16 + v); hi = -1; }
    }
    if (hi >= 0) I.raise("ValueError", "fromhex(): niepełny bajt");
    return mkBytes(out);
}

static Value bDecode(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 2, "decode");
    std::string errors = "strict";
    errorsArg(I, a, 1, errors);
    return mkStr(decodeBytes(I, B(self), encArg(I, a, 0, "decode"), errors));
}
static Value bHex(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 1, "hex");
    std::string sep = a.pos.empty() ? "" : argStr(I, a, 0, "hex");
    static const char* h = "0123456789abcdef";
    std::string o;
    for (size_t i = 0; i < B(self).size(); i++) {
        unsigned char c = (unsigned char)B(self)[i];
        if (i && !sep.empty()) o += sep;
        o += h[c >> 4];
        o += h[c & 15];
    }
    return mkStr(o);
}
static std::string bytesArg(Interp& I, const Args& a, size_t i, const char* fn) {
    const Value& v = a.pos.at(i);
    if (isKind(v, Kind::Bytes)) return B(v);
    if (v.isInt() && v.i >= 0 && v.i < 256) return std::string(1, (char)v.i);
    I.raise("TypeError", std::string(fn) + "(): argument musi być typu bytes, nie '" + I.typeName(v) + "'");
}
static Value bStartswith(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "startswith");
    std::string p = bytesArg(I, a, 0, "startswith");
    return Value::boolean(B(self).compare(0, p.size(), p) == 0 && B(self).size() >= p.size());
}
static Value bEndswith(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "endswith");
    std::string p = bytesArg(I, a, 0, "endswith");
    const std::string& s = B(self);
    return Value::boolean(s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0);
}
static Value bFind(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "find");
    size_t p = B(self).find(bytesArg(I, a, 0, "find"));
    return Value::integer(p == std::string::npos ? -1 : (int64_t)p);
}
static Value bCount(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "count");
    std::string p = bytesArg(I, a, 0, "count");
    if (p.empty()) return Value::integer((int64_t)B(self).size() + 1);
    int64_t n = 0;
    for (size_t pos = 0; (pos = B(self).find(p, pos)) != std::string::npos; pos += p.size()) n++;
    return Value::integer(n);
}
static Value bReplace(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "replace");
    std::string from = bytesArg(I, a, 0, "replace"), to = bytesArg(I, a, 1, "replace"), s = B(self);
    if (from.empty()) return self;
    std::string o;
    size_t pos = 0, f;
    while ((f = s.find(from, pos)) != std::string::npos) { o += s.substr(pos, f - pos) + to; pos = f + from.size(); }
    return mkBytes(o + s.substr(pos));
}
static Value bToList(Interp&, Value self, Args&) {
    std::vector<Value> v;
    for (unsigned char c : B(self)) v.push_back(Value::integer(c));
    return mkList(v);
}
static Value bSplit(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 1, "split");
    std::vector<Value> out;
    const std::string& s = B(self);
    if (a.pos.empty()) {
        size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() && std::isspace((unsigned char)s[i])) i++;
            size_t st = i;
            while (i < s.size() && !std::isspace((unsigned char)s[i])) i++;
            if (i > st) out.push_back(mkBytes(s.substr(st, i - st)));
        }
        return mkList(out);
    }
    std::string sep = bytesArg(I, a, 0, "split");
    if (sep.empty()) I.raise("ValueError", "split(): pusty separator");
    size_t pos = 0, f;
    while ((f = s.find(sep, pos)) != std::string::npos) { out.push_back(mkBytes(s.substr(pos, f - pos))); pos = f + sep.size(); }
    out.push_back(mkBytes(s.substr(pos)));
    return mkList(out);
}

// ---------------------------------------------------------------- operacje ASCII (jak w Pythonie)
template <class Fn> Value bMap(Interp& I, const Value& self, Args& a, const char* n, Fn f) {
    argCount(I, a, 0, 0, n);
    std::string s = B(self);
    for (auto& c : s) c = f((unsigned char)c);
    return mkBytes(s);
}
Value bUpper(Interp& I, Value self, Args& a) { return bMap(I, self, a, "upper", [](unsigned char c) { return (char)(c >= 'a' && c <= 'z' ? c - 32 : c); }); }
Value bLower(Interp& I, Value self, Args& a) { return bMap(I, self, a, "lower", [](unsigned char c) { return (char)(c >= 'A' && c <= 'Z' ? c + 32 : c); }); }
bool bWs(unsigned char c) { return c == 32 || (c >= 9 && c <= 13); }
Value bStripImpl(Interp& I, const Value& self, Args& a, const char* n, bool l, bool r) {
    argCount(I, a, 0, 1, n);
    const std::string& s = B(self);
    std::string chars = a.pos.empty() || a.pos[0].isNone() ? std::string() : bytesArg(I, a, 0, n);
    auto strip = [&](unsigned char c) { return chars.empty() ? bWs(c) : chars.find((char)c) != std::string::npos; };
    size_t b = 0, e = s.size();
    if (l) while (b < e && strip((unsigned char)s[b])) b++;
    if (r) while (e > b && strip((unsigned char)s[e - 1])) e--;
    return mkBytes(s.substr(b, e - b));
}
Value bStrip(Interp& I, Value self, Args& a) { return bStripImpl(I, self, a, "strip", true, true); }
Value bLstrip(Interp& I, Value self, Args& a) { return bStripImpl(I, self, a, "lstrip", true, false); }
Value bRstrip(Interp& I, Value self, Args& a) { return bStripImpl(I, self, a, "rstrip", false, true); }
Value bJoin(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "join");
    std::string out;
    bool first = true;
    for (auto& v : I.toVector(a.pos[0])) {
        if (!isKind(v, Kind::Bytes)) I.raise("TypeError", "join(): elementy muszą być typu bytes, nie '" + I.typeName(v) + "'");
        if (!first) out += B(self);
        first = false;
        out += as<BytesObj>(v)->data;
    }
    return mkBytes(out);
}
Value bIndex(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "index");
    size_t p = B(self).find(bytesArg(I, a, 0, "index"));
    if (p == std::string::npos) I.raise("ValueError", "index(): nie znaleziono podciągu");
    return Value::integer((int64_t)p);
}
template <class P> Value bIs(Interp& I, const Value& self, Args& a, const char* n, P p) {
    argCount(I, a, 0, 0, n);
    const std::string& s = B(self);
    if (s.empty()) return Value::boolean(false);
    for (unsigned char c : s) if (!p(c)) return Value::boolean(false);
    return Value::boolean(true);
}
Value bIsdigit(Interp& I, Value self, Args& a) { return bIs(I, self, a, "isdigit", [](unsigned char c) { return c >= '0' && c <= '9'; }); }
Value bIsalpha(Interp& I, Value self, Args& a) { return bIs(I, self, a, "isalpha", [](unsigned char c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }); }
Value bIsspace(Interp& I, Value self, Args& a) { return bIs(I, self, a, "isspace", bWs); }
Value bSplitlines(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "splitlines");
    const std::string& s = B(self);
    std::vector<Value> out;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = i;
        while (j < s.size() && s[j] != 10 && s[j] != 13) j++;
        out.push_back(mkBytes(s.substr(i, j - i)));
        if (j < s.size() && s[j] == 13 && j + 1 < s.size() && s[j + 1] == 10) j++;
        i = j + 1;
    }
    return mkList(out);
}
// b.xor(klucz): XOR z kluczem powtarzanym cyklicznie (np. maska ramki WebSocket); rozszerzenie Axiom
static Value bXor(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "xor");
    std::string k = bytesArg(I, a, 0, "xor");
    const std::string& s = B(self);
    if (k.empty()) I.raise("ValueError", "xor(): pusty klucz");
    std::string o(s.size(), '\0');
    for (size_t i = 0; i < s.size(); i++) o[i] = (char)(s[i] ^ k[i % k.size()]);
    return mkBytes(o);
}

bool bytesMethod(int name, NativeFn& out) {
    static const std::pair<const char*, NativeFn> table[] = {
        {"decode", bDecode}, {"hex", bHex}, {"startswith", bStartswith}, {"endswith", bEndswith}, {"find", bFind},
        {"count", bCount}, {"replace", bReplace}, {"to_list", bToList}, {"split", bSplit},
        {"upper", bUpper}, {"lower", bLower}, {"strip", bStrip}, {"lstrip", bLstrip}, {"rstrip", bRstrip}, {"join", bJoin},
        {"index", bIndex}, {"isdigit", bIsdigit}, {"isalpha", bIsalpha}, {"isspace", bIsspace}, {"splitlines", bSplitlines},
        {"xor", bXor},
    };
    for (auto& t : table) if (intern(t.first) == name) { out = t.second; return true; }
    return false;
}

Value strEncode(Interp& I, const std::string& s, Args& a) {
    argCount(I, a, 0, 2, "encode");
    std::string errors = "strict";
    errorsArg(I, a, 1, errors);
    return mkBytes(encodeText(I, s, encArg(I, a, 0, "encode"), errors));
}

void installBytes(Interp& I, const EnvRef& builtins) {
    ClassObj* c = I.cls("bytes");
    c->ctor = ctorBytes;
    c->attrs[intern("fromhex")] = mkBuiltin("fromhex", bytesFromhex);
    (void)builtins;
}

} // namespace ax
