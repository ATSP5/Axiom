// Axiom — biblioteka standardowa (cz. 2): rozszerzenia os / os.path / time, secrets, hmac, struct, toml, xml, pickle.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "native.h"
#include "tools.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <random>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace ax {

using namespace nat;
namespace fs = std::filesystem;
double fileTimeSeconds(const std::filesystem::file_time_type& t);   // stdlib.cpp

namespace {

fs::path P(const std::string& s) { return fs::u8path(s); }
std::string S(const fs::path& p) { auto u = p.u8string(); return std::string(u.begin(), u.end()); }

// ======================================================================= os / os.path / time
Value osGetpid(Interp&, Value, Args&) {
#ifdef _WIN32
    return Value::integer(_getpid());
#else
    return Value::integer(getpid());
#endif
}
std::string randomBytes(size_t n) {
    static std::random_device rd;
    std::string out(n, '\0');
    for (size_t i = 0; i < n; i += 4) {
        uint32_t r = rd();
        for (size_t k = 0; k < 4 && i + k < n; k++) out[i + k] = (char)((r >> (8 * k)) & 255);
    }
    return out;
}
Value osUrandom(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "urandom"); return mkBytes(randomBytes((size_t)std::max<int64_t>(0, argInt(I, a, 0, "urandom")))); }
ClassObj* g_statCls;
Value osStat(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "stat");
    std::string path = strOf(I, a.pos[0]);
    std::error_code ec;
    auto st = fs::status(P(path), ec);
    if (ec || !fs::exists(st)) I.raise("FileNotFoundError", "stat(): nie znaleziono '" + path + "'");
    Value r = newInst(I, g_statCls);
    bool dir = fs::is_directory(st);
    F(r, "st_size") = Value::integer(dir ? 0 : (int64_t)fs::file_size(P(path), ec));
    auto ft = fs::last_write_time(P(path), ec);
    F(r, "st_mtime") = Value::flt(fileTimeSeconds(ft));
    F(r, "is_dir") = Value::boolean(dir);
    F(r, "is_file") = Value::boolean(fs::is_regular_file(st));
    return r;
}
Value pSplit(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "split");
    std::string s = strOf(I, a.pos[0]);
    size_t p = s.find_last_of("/\\");
    if (p == std::string::npos) return mkTuple({mkStr(""), mkStr(s)});
    std::string head = s.substr(0, p);
    if (head.empty() || (head.size() == 2 && head[1] == ':')) head = s.substr(0, p + 1);
    return mkTuple({mkStr(head), mkStr(s.substr(p + 1))});
}
Value pNormpath(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "normpath");
    std::string s = S(P(strOf(I, a.pos[0])).lexically_normal().make_preferred());
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\') && !(s.size() == 3 && s[1] == ':')) s.pop_back();
    return mkStr(s.empty() ? "." : s);
}
Value pIsabs(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "isabs"); return Value::boolean(P(strOf(I, a.pos[0])).is_absolute()); }
Value pRelpath(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "relpath");
    std::error_code ec;
    fs::path base = a.pos.size() > 1 ? fs::absolute(P(strOf(I, a.pos[1])), ec) : fs::current_path(ec);
    return mkStr(S(fs::absolute(P(strOf(I, a.pos[0])), ec).lexically_relative(base).make_preferred()));
}
std::string homeDir() {
    for (const char* v : {"USERPROFILE", "HOME"}) if (const char* h = std::getenv(v)) if (*h) return h;
    return ".";
}
Value pExpanduser(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "expanduser");
    std::string s = strOf(I, a.pos[0]);
    if (!s.empty() && s[0] == '~' && (s.size() == 1 || s[1] == '/' || s[1] == '\\')) s = homeDir() + s.substr(1);
    return mkStr(s);
}
Value pRealpath(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "realpath");
    std::error_code ec;
    fs::path r = fs::weakly_canonical(P(strOf(I, a.pos[0])), ec);
    return mkStr(ec ? strOf(I, a.pos[0]) : S(r));
}
Value pIslink(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "islink"); std::error_code ec; return Value::boolean(fs::is_symlink(P(strOf(I, a.pos[0])), ec)); }

std::tm localTm(double t) {
    std::time_t tt = (std::time_t)t;
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return tm;
}
double nowEpoch() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }
Value tStrftime(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "strftime");
    std::tm tm = localTm(a.pos.size() > 1 ? argNum(I, a, 1, "strftime") : nowEpoch());
    char buf[512];
    size_t n = std::strftime(buf, sizeof buf, strOf(I, a.pos[0]).c_str(), &tm);
    return mkStr(std::string(buf, n));
}
Value tTimeNs(Interp&, Value, Args&) {
    return Value::integer(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}
Value tProcessTime(Interp&, Value, Args&) { return Value::flt((double)std::clock() / CLOCKS_PER_SEC); }
Value tCtime(Interp& I, Value, Args& a) {
    std::tm tm = localTm(a.pos.empty() ? nowEpoch() : argNum(I, a, 0, "ctime"));
    char buf[64];
    size_t n = std::strftime(buf, sizeof buf, "%a %b %d %H:%M:%S %Y", &tm);
    return mkStr(std::string(buf, n));
}
// localtime(t = teraz) -> krotka nazwana (rok, miesiąc, dzień, godzina, minuta, sekunda, dzień tygodnia 0 = pon., dzień roku)
Value tLocaltime(Interp& I, Value, Args& a) {
    std::tm tm = localTm(a.pos.empty() ? nowEpoch() : argNum(I, a, 0, "localtime"));
    auto t = std::make_shared<TupleObj>();
    const char* names[] = {"tm_year", "tm_mon", "tm_mday", "tm_hour", "tm_min", "tm_sec", "tm_wday", "tm_yday"};
    int vals[] = {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (tm.tm_wday + 6) % 7, tm.tm_yday + 1};
    for (int i = 0; i < 8; i++) { t->items.push_back(Value::integer(vals[i])); t->names.push_back(intern(names[i])); }
    return Value::obj(t);
}

// ======================================================================= secrets / hmac
const char* kB64Url = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
std::string hexOf(const std::string& d) {
    static const char* h = "0123456789abcdef";
    std::string o;
    for (unsigned char c : d) { o += h[c >> 4]; o += h[c & 15]; }
    return o;
}
int64_t nbytesArg(Interp& I, Args& a, const char* fn) { return a.pos.empty() || a.pos[0].isNone() ? 32 : std::max<int64_t>(0, argInt(I, a, 0, fn)); }
Value secTokenBytes(Interp& I, Value, Args& a) { return mkBytes(randomBytes((size_t)nbytesArg(I, a, "token_bytes"))); }
Value secTokenHex(Interp& I, Value, Args& a) { return mkStr(hexOf(randomBytes((size_t)nbytesArg(I, a, "token_hex")))); }
Value secTokenUrlsafe(Interp& I, Value, Args& a) {
    std::string d = randomBytes((size_t)nbytesArg(I, a, "token_urlsafe")), o;
    for (size_t i = 0; i < d.size(); i += 3) {
        uint32_t v = (unsigned char)d[i] << 16;
        if (i + 1 < d.size()) v |= (unsigned char)d[i + 1] << 8;
        if (i + 2 < d.size()) v |= (unsigned char)d[i + 2];
        o += kB64Url[(v >> 18) & 63];
        o += kB64Url[(v >> 12) & 63];
        if (i + 1 < d.size()) o += kB64Url[(v >> 6) & 63];
        if (i + 2 < d.size()) o += kB64Url[v & 63];
    }
    return mkStr(o);
}
uint64_t secureBelow(uint64_t n) {
    uint64_t limit = UINT64_MAX - UINT64_MAX % n, r;
    do { std::string b = randomBytes(8); std::memcpy(&r, b.data(), 8); } while (r >= limit);
    return r % n;
}
Value secRandbelow(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "randbelow");
    int64_t n = argInt(I, a, 0, "randbelow");
    if (n <= 0) I.raise("ValueError", "randbelow(): górna granica musi być dodatnia");
    return Value::integer((int64_t)secureBelow((uint64_t)n));
}
Value secChoice(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "choice");
    auto items = I.toVector(a.pos[0]);
    if (items.empty()) I.raise("IndexError", "choice(): pusta sekwencja");
    return items[(size_t)secureBelow(items.size())];
}
Value secCompare(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "compare_digest");
    const std::string &x = dataOf(I, a.pos[0], "compare_digest"), &y = dataOf(I, a.pos[1], "compare_digest");
    unsigned char diff = x.size() == y.size() ? 0 : 1;
    for (size_t i = 0; i < x.size() && i < y.size(); i++) diff |= (unsigned char)(x[i] ^ y[i]);
    return Value::boolean(diff == 0);
}
std::string hashBytes(Interp& I, const std::string& algo, const std::string& data) {
    Value hl = I.importModule("hashlib", 0);
    Value h = I.call1(I.getAttr(hl, intern(algo)), mkBytes(data));
    Args none;
    Value d = I.callMethod(h, intern("digest"), none);
    return as<BytesObj>(d)->data;
}
std::string hmacDigest(Interp& I, std::string key, const std::string& msg, const std::string& algo) {
    size_t block = algo == "sha512" || algo == "sha384" ? 128 : 64;
    if (key.size() > block) key = hashBytes(I, algo, key);
    key.resize(block, '\0');
    std::string ipad(block, '\0'), opad(block, '\0');
    for (size_t i = 0; i < block; i++) { ipad[i] = (char)(key[i] ^ 0x36); opad[i] = (char)(key[i] ^ 0x5c); }
    return hashBytes(I, algo, opad + hashBytes(I, algo, ipad + msg));
}
std::string hmacArgs(Interp& I, Args& a, const char* fn) {
    argCount(I, a, 2, 3, fn);
    std::string algo = a.pos.size() > 2 ? strOf(I, a.pos[2]) : strOf(I, kw(a, "digest", mkStr("sha256")));
    return hmacDigest(I, dataOf(I, a.pos[0], fn), dataOf(I, a.pos[1], fn), algo);
}
Value hmacDigestFn(Interp& I, Value, Args& a) { return mkBytes(hmacArgs(I, a, "digest")); }
Value hmacHexFn(Interp& I, Value, Args& a) { return mkStr(hexOf(hmacArgs(I, a, "hexdigest"))); }

// ======================================================================= struct
struct Fmt { char order = '<'; std::vector<std::pair<char, size_t>> items; };
Fmt parseFmt(Interp& I, const std::string& f) {
    Fmt out;
    size_t i = 0;
    if (i < f.size() && std::strchr("<>=!@", f[i])) { out.order = (f[i] == '>' || f[i] == '!') ? '>' : '<'; i++; }
    while (i < f.size()) {
        if (f[i] == ' ') { i++; continue; }
        size_t n = 0;
        bool has = false;
        while (i < f.size() && std::isdigit((unsigned char)f[i])) { n = n * 10 + (size_t)(f[i++] - '0'); has = true; }
        if (i >= f.size() || !std::strchr("xcbB?hHiIlLqQefds", f[i])) I.raise("ValueError", "struct: nieprawidłowy format '" + f + "'");
        out.items.push_back({f[i++], has ? n : 1});
    }
    return out;
}
size_t fmtSize(char c) {
    switch (c) {
        case 'x': case 'c': case 'b': case 'B': case '?': case 's': return 1;
        case 'h': case 'H': case 'e': return 2;
        case 'i': case 'I': case 'l': case 'L': case 'f': return 4;
        default: return 8;
    }
}
Value structCalcsize(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "calcsize");
    size_t n = 0;
    for (auto& it : parseFmt(I, strOf(I, a.pos[0])).items) n += fmtSize(it.first) * it.second;
    return Value::integer((int64_t)n);
}
void putInt(std::string& o, uint64_t v, size_t n, char order) {
    for (size_t k = 0; k < n; k++) o += (char)((v >> (8 * (order == '<' ? k : n - 1 - k))) & 255);
}
uint64_t getInt(const std::string& d, size_t at, size_t n, char order) {
    uint64_t v = 0;
    for (size_t k = 0; k < n; k++) v |= (uint64_t)(unsigned char)d[at + k] << (8 * (order == '<' ? k : n - 1 - k));
    return v;
}
Value structPack(Interp& I, Value, Args& a) {
    if (a.pos.empty()) I.raise("TypeError", "pack(): brak formatu");
    Fmt f = parseFmt(I, strOf(I, a.pos[0]));
    std::string o;
    size_t ai = 1;
    auto next = [&]() -> const Value& {
        if (ai >= a.pos.size()) I.raise("ValueError", "pack(): za mało wartości dla formatu");
        return a.pos[ai++];
    };
    for (auto& it : f.items) {
        char c = it.first;
        if (c == 'x') { o.append(it.second, '\0'); continue; }
        if (c == 's') {
            std::string d = dataOf(I, next(), "pack");
            d.resize(it.second, '\0');
            o += d;
            continue;
        }
        for (size_t k = 0; k < it.second; k++) {
            const Value& v = next();
            if (c == 'c') { const std::string& d = dataOf(I, v, "pack"); o += d.empty() ? '\0' : d[0]; }
            else if (c == 'f') { float x = (float)v.num(); uint32_t u; std::memcpy(&u, &x, 4); putInt(o, u, 4, f.order); }
            else if (c == 'd') { double x = v.num(); uint64_t u; std::memcpy(&u, &x, 8); putInt(o, u, 8, f.order); }
            else if (c == '?') o += (char)(I.truthy(v) ? 1 : 0);
            else {
                if (!v.isInt() && !v.isBool()) I.raise("TypeError", "pack(): format '" + std::string(1, c) + "' wymaga liczby całkowitej");
                int64_t x = v.isBool() ? v.b : v.i;
                size_t n = fmtSize(c);
                bool isSigned = std::islower((unsigned char)c) != 0;
                if (n < 8) {
                    int64_t lo = isSigned ? -(1LL << (8 * n - 1)) : 0, hi = isSigned ? (1LL << (8 * n - 1)) - 1 : (1LL << (8 * n)) - 1;
                    if (x < lo || x > hi) I.raise("OverflowError", "pack(): wartość " + std::to_string(x) + " poza zakresem formatu '" + std::string(1, c) + "'");
                }
                putInt(o, (uint64_t)x, n, f.order);
            }
        }
    }
    if (ai != a.pos.size()) I.raise("ValueError", "pack(): za dużo wartości dla formatu");
    return mkBytes(o);
}
Value structUnpack(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "unpack");
    Fmt f = parseFmt(I, strOf(I, a.pos[0]));
    const std::string& d = dataOf(I, a.pos[1], "unpack");
    size_t need = 0;
    for (auto& it : f.items) need += fmtSize(it.first) * it.second;
    if (d.size() != need) I.raise("ValueError", "unpack(): dane mają " + std::to_string(d.size()) + " bajtów, format wymaga " + std::to_string(need));
    std::vector<Value> out;
    size_t at = 0;
    for (auto& it : f.items) {
        char c = it.first;
        if (c == 'x') { at += it.second; continue; }
        if (c == 's') { out.push_back(mkBytes(d.substr(at, it.second))); at += it.second; continue; }
        for (size_t k = 0; k < it.second; k++) {
            size_t n = fmtSize(c);
            if (c == 'c') out.push_back(mkBytes(d.substr(at, 1)));
            else if (c == 'f') { uint32_t u = (uint32_t)getInt(d, at, 4, f.order); float x; std::memcpy(&x, &u, 4); out.push_back(Value::flt(x)); }
            else if (c == 'd') { uint64_t u = getInt(d, at, 8, f.order); double x; std::memcpy(&x, &u, 8); out.push_back(Value::flt(x)); }
            else if (c == '?') out.push_back(Value::boolean(d[at] != 0));
            else {
                uint64_t u = getInt(d, at, n, f.order);
                int64_t x = (int64_t)u;
                if (std::islower((unsigned char)c) && n < 8 && (u >> (8 * n - 1))) x = (int64_t)(u | (~0ULL << (8 * n)));
                out.push_back(Value::integer(x));
            }
            at += n;
        }
    }
    return mkTuple(out);
}

// ======================================================================= toml
struct Toml {
    Interp& I;
    const std::string& s;
    size_t i = 0;
    int line = 1;
    [[noreturn]] void err(const std::string& m) { I.raise("ValueError", "TOML (linia " + std::to_string(line) + "): " + m); }
    void ws() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++; }
    void skipLine() {
        ws();
        if (i < s.size() && s[i] == '#') while (i < s.size() && s[i] != '\n') i++;
    }
    void wsNl() {
        for (;;) {
            skipLine();
            if (i < s.size() && (s[i] == '\n' || s[i] == '\r')) { if (s[i] == '\n') line++; i++; continue; }
            break;
        }
    }
    std::string key() {
        ws();
        if (i < s.size() && (s[i] == '"' || s[i] == '\'')) return str();
        size_t b = i;
        while (i < s.size() && (std::isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '-' || (unsigned char)s[i] >= 0x80)) i++;
        if (b == i) err("oczekiwano nazwy klucza");
        return s.substr(b, i - b);
    }
    std::vector<std::string> dottedKey() {
        std::vector<std::string> parts{key()};
        for (;;) { ws(); if (i < s.size() && s[i] == '.') { i++; parts.push_back(key()); } else break; }
        return parts;
    }
    std::string str() {
        char q = s[i];
        bool multi = s.compare(i, 3, std::string(3, q)) == 0;
        i += multi ? 3 : 1;
        if (multi && i < s.size() && s[i] == '\r') i++;
        if (multi && i < s.size() && s[i] == '\n') { i++; line++; }
        std::string out;
        for (;;) {
            if (i >= s.size()) err("niezakończony tekst");
            if (multi ? s.compare(i, 3, std::string(3, q)) == 0 : s[i] == q) { i += multi ? 3 : 1; break; }
            char c = s[i++];
            if (c == '\n') { if (!multi) err("niezakończony tekst"); line++; }
            if (c == '\\' && q == '"') {
                if (i >= s.size()) err("niezakończony tekst");
                char e = s[i++];
                switch (e) {
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    case 'r': out += '\r'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case 'u': case 'U': {
                        size_t n = e == 'u' ? 4 : 8;
                        if (i + n > s.size()) err("niepełna sekwencja \\u");
                        utf8Append(out, (uint32_t)std::stoul(s.substr(i, n), nullptr, 16));
                        i += n;
                        break;
                    }
                    case '\n': line++; while (i < s.size() && std::isspace((unsigned char)s[i])) { if (s[i] == '\n') line++; i++; } break;
                    default: err(std::string("nieznana sekwencja \\") + e);
                }
            } else out += c;
        }
        return out;
    }
    Value value() {
        ws();
        if (i >= s.size()) err("oczekiwano wartości");
        char c = s[i];
        if (c == '"' || c == '\'') return mkStr(str());
        if (c == '[') {
            i++;
            std::vector<Value> items;
            for (;;) {
                wsNl();
                if (i < s.size() && s[i] == ']') { i++; break; }
                items.push_back(value());
                wsNl();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == ']') { i++; break; }
                err("oczekiwano ',' lub ']'");
            }
            return mkList(items);
        }
        if (c == '{') {
            i++;
            Value d = mkDict();
            ws();
            if (i < s.size() && s[i] == '}') { i++; return d; }
            for (;;) {
                auto k = dottedKey();
                ws();
                if (i >= s.size() || s[i] != '=') err("oczekiwano '='");
                i++;
                assign(d, k, value());
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == '}') { i++; break; }
                err("oczekiwano ',' lub '}'");
            }
            return d;
        }
        size_t b = i;
        while (i < s.size() && !std::strchr(",]}#\n\r", s[i])) i++;
        std::string t = s.substr(b, i - b);
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
        if (t == "true") return Value::boolean(true);
        if (t == "false") return Value::boolean(false);
        if (t == "inf" || t == "+inf") return Value::flt(INFINITY);
        if (t == "-inf") return Value::flt(-INFINITY);
        if (t == "nan" || t == "+nan" || t == "-nan") return Value::flt(NAN);
        std::string n;
        for (char ch : t) if (ch != '_') n += ch;
        if (n.empty()) err("oczekiwano wartości");
        // data / czas zostają tekstem w formacie ISO
        if (n.size() >= 8 && std::isdigit((unsigned char)n[0]) && (n.find('-', 1) == 4 || n.find(':') == 2)) return mkStr(t);
        try {
            size_t used = 0;
            if (n.size() > 2 && n[0] == '0' && (n[1] == 'x' || n[1] == 'o' || n[1] == 'b')) {
                int64_t v = std::stoll(n.substr(2), &used, n[1] == 'x' ? 16 : n[1] == 'o' ? 8 : 2);
                if (used != n.size() - 2) err("nieprawidłowa liczba '" + t + "'");
                return Value::integer(v);
            }
            if (n.find_first_of(".eE") == std::string::npos) {
                int64_t v = std::stoll(n, &used);
                if (used != n.size()) err("nieprawidłowa wartość '" + t + "'");
                return Value::integer(v);
            }
            double v = std::stod(n, &used);
            if (used != n.size()) err("nieprawidłowa wartość '" + t + "'");
            return Value::flt(v);
        } catch (std::exception&) { err("nieprawidłowa wartość '" + t + "'"); }
    }
    Value descend(Value d, const std::vector<std::string>& path, size_t upTo, bool arrayLast) {
        for (size_t k = 0; k < upTo; k++) {
            Value key = mkStr(path[k]);
            Value* nx = as<DictObj>(d)->find(key);
            bool last = k + 1 == upTo;
            if (!nx) {
                Value fresh = last && arrayLast ? mkList({mkDict()}) : mkDict();
                as<DictObj>(d)->set(key, fresh);
                d = last && arrayLast ? as<ListObj>(fresh)->items[0] : fresh;
                continue;
            }
            Value cur = *nx;
            if (isKind(cur, Kind::List)) {
                if (last && arrayLast) { Value t = mkDict(); as<ListObj>(cur)->items.push_back(t); d = t; }
                else { if (as<ListObj>(cur)->items.empty()) err("pusta tablica tabel '" + path[k] + "'"); d = as<ListObj>(cur)->items.back(); }
            } else if (isKind(cur, Kind::Dict)) {
                if (last && arrayLast) err("'" + path[k] + "' jest już zwykłą tabelą");
                d = cur;
            } else err("klucz '" + path[k] + "' ma już wartość");
            if (!isKind(d, Kind::Dict)) err("klucz '" + path[k] + "' nie jest tabelą");
        }
        return d;
    }
    void assign(Value table, const std::vector<std::string>& k, const Value& v) {
        Value d = descend(table, k, k.size() - 1, false);
        Value key = mkStr(k.back());
        if (as<DictObj>(d)->find(key)) err("powtórzony klucz '" + k.back() + "'");
        as<DictObj>(d)->set(key, v);
    }
    Value parse() {
        Value root = mkDict(), cur = root;
        for (;;) {
            wsNl();
            if (i >= s.size()) break;
            if (s[i] == '[') {
                bool arr = s.compare(i, 2, "[[") == 0;
                i += arr ? 2 : 1;
                auto path = dottedKey();
                ws();
                if (s.compare(i, arr ? 2 : 1, arr ? "]]" : "]") != 0) err("oczekiwano zamknięcia nagłówka tabeli");
                i += arr ? 2 : 1;
                cur = descend(root, path, path.size(), arr);
            } else {
                auto k = dottedKey();
                ws();
                if (i >= s.size() || s[i] != '=') err("oczekiwano '=' po kluczu '" + k.back() + "'");
                i++;
                assign(cur, k, value());
            }
            skipLine();
            if (i < s.size() && s[i] != '\n' && s[i] != '\r') err("nieoczekiwane znaki na końcu linii");
        }
        return root;
    }
};
std::string tomlStr(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"') o += "\\\""; else if (c == '\\') o += "\\\\"; else if (c == '\n') o += "\\n"; else if (c == '\t') o += "\\t";
        else if (c == '\r') o += "\\r"; else if (c < 32) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; } else o += (char)c;
    }
    return o + "\"";
}
std::string tomlKey(const std::string& k) {
    bool bare = !k.empty();
    for (unsigned char c : k) if (!(std::isalnum(c) || c == '_' || c == '-')) bare = false;
    return bare ? k : tomlStr(k);
}
std::string tomlInline(Interp& I, const Value& v) {
    if (v.isBool()) return v.b ? "true" : "false";
    if (v.isInt()) return std::to_string(v.i);
    if (v.isFloat()) { if (std::isinf(v.f)) return v.f > 0 ? "inf" : "-inf"; if (std::isnan(v.f)) return "nan"; std::string s = fmtFloat(v.f); return s.find_first_of(".e") == std::string::npos ? s + ".0" : s; }
    if (isKind(v, Kind::Str)) return tomlStr(as<StrObj>(v)->s);
    if (isKind(v, Kind::List) || isKind(v, Kind::Tuple)) {
        std::string o = "[";
        bool first = true;
        for (auto& x : I.toVector(v)) { if (!first) o += ", "; first = false; o += tomlInline(I, x); }
        return o + "]";
    }
    if (isKind(v, Kind::Dict)) {
        std::string o = "{";
        bool first = true;
        as<DictObj>(v)->each([&](const Value& k, const Value& x) { if (!first) o += ", "; first = false; o += tomlKey(strOf(I, k)) + " = " + tomlInline(I, x); });
        return o + "}";
    }
    if (v.isNone()) I.raise("TypeError", "TOML nie ma wartości none");
    return tomlStr(I.str(v));
}
bool isTableArray(const Value& v) {
    if (!isKind(v, Kind::List) || as<ListObj>(v)->items.empty()) return false;
    for (auto& x : as<ListObj>(v)->items) if (!isKind(x, Kind::Dict)) return false;
    return true;
}
void tomlTable(Interp& I, const Value& d, const std::string& prefix, std::string& out) {
    as<DictObj>(d)->each([&](const Value& k, const Value& v) {
        if (isKind(v, Kind::Dict) || isTableArray(v)) return;
        out += tomlKey(strOf(I, k)) + " = " + tomlInline(I, v) + "\n";
    });
    as<DictObj>(d)->each([&](const Value& k, const Value& v) {
        std::string name = prefix.empty() ? tomlKey(strOf(I, k)) : prefix + "." + tomlKey(strOf(I, k));
        if (isKind(v, Kind::Dict)) {
            if (!out.empty()) out += "\n";
            out += "[" + name + "]\n";
            tomlTable(I, v, name, out);
        } else if (isTableArray(v)) {
            for (auto& t : as<ListObj>(v)->items) {
                if (!out.empty()) out += "\n";
                out += "[[" + name + "]]\n";
                tomlTable(I, t, name, out);
            }
        }
    });
}
Value tomlLoads(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "loads");
    std::string src = strOf(I, a.pos[0]);
    Toml t{I, src};
    return t.parse();
}
Value tomlLoad(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "load");
    std::string path = strOf(I, a.pos[0]), src;
    if (!readAllFile(path, src)) I.raise("FileNotFoundError", "toml.load(): nie można otworzyć pliku '" + path + "'");
    Toml t{I, src};
    return t.parse();
}
Value tomlDumps(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "dumps");
    if (!isKind(a.pos[0], Kind::Dict)) I.raise("TypeError", "toml.dumps(): oczekiwano słownika");
    std::string out;
    tomlTable(I, a.pos[0], "", out);
    return mkStr(out);
}
Value tomlDump(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "dump");
    Args b;
    b.pos.push_back(a.pos[0]);
    Value s = tomlDumps(I, Value(), b);
    if (!writeAllFile(strOf(I, a.pos[1]), as<StrObj>(s)->s)) I.raise("OSError", "toml.dump(): nie można zapisać pliku '" + strOf(I, a.pos[1]) + "'");
    return Value();
}

// ======================================================================= xml
ClassObj* g_elemCls;
Value newElem(Interp& I, const std::string& tag) {
    Value e = newInst(I, g_elemCls);
    F(e, "tag") = mkStr(tag);
    F(e, "attrib") = mkDict();
    F(e, "text") = mkStr("");
    F(e, "tail") = mkStr("");
    F(e, "children") = mkList();
    return e;
}
std::string xmlUnescape(Interp& I, const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '&') { o += s[i]; continue; }
        size_t e = s.find(';', i);
        if (e == std::string::npos) { o += '&'; continue; }
        std::string n = s.substr(i + 1, e - i - 1);
        if (n == "lt") o += '<'; else if (n == "gt") o += '>'; else if (n == "amp") o += '&'; else if (n == "quot") o += '"'; else if (n == "apos") o += '\'';
        else if (!n.empty() && n[0] == '#') {
            try { utf8Append(o, (uint32_t)(n.size() > 1 && (n[1] == 'x' || n[1] == 'X') ? std::stoul(n.substr(2), nullptr, 16) : std::stoul(n.substr(1)))); }
            catch (std::exception&) { I.raise("ValueError", "XML: nieprawidłowa encja &" + n + ";"); }
        } else { o += "&" + n + ";"; }
        i = e;
    }
    return o;
}
std::string xmlEscapeText(const std::string& s, bool attr) {
    std::string o;
    for (char c : s) {
        if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '&') o += "&amp;"; else if (attr && c == '"') o += "&quot;"; else o += c;
    }
    return o;
}
struct Xml {
    Interp& I;
    const std::string& s;
    size_t i = 0;
    [[noreturn]] void err(const std::string& m) {
        int line = 1;
        for (size_t k = 0; k < i && k < s.size(); k++) if (s[k] == '\n') line++;
        I.raise("ValueError", "XML (linia " + std::to_string(line) + "): " + m);
    }
    void ws() { while (i < s.size() && std::isspace((unsigned char)s[i])) i++; }
    void misc() {   // prolog, komentarze, DOCTYPE
        for (;;) {
            ws();
            if (s.compare(i, 4, "<!--") == 0) { size_t e = s.find("-->", i); if (e == std::string::npos) err("niezamknięty komentarz"); i = e + 3; }
            else if (s.compare(i, 2, "<?") == 0) { size_t e = s.find("?>", i); if (e == std::string::npos) err("niezamknięta instrukcja <?"); i = e + 2; }
            else if (s.compare(i, 2, "<!") == 0 && s.compare(i, 9, "<![CDATA[") != 0) { size_t e = s.find('>', i); if (e == std::string::npos) err("niezamknięta deklaracja"); i = e + 1; }
            else break;
        }
    }
    std::string name() {
        size_t b = i;
        while (i < s.size() && !std::isspace((unsigned char)s[i]) && !std::strchr("=/>", s[i])) i++;
        if (b == i) err("oczekiwano nazwy");
        return s.substr(b, i - b);
    }
    Value element(int depth) {
        if (depth > 2000) err("zbyt głębokie zagnieżdżenie");
        if (i >= s.size() || s[i] != '<') err("oczekiwano '<'");
        i++;
        std::string tag = name();
        Value e = newElem(I, tag);
        for (;;) {
            ws();
            if (i >= s.size()) err("niezamknięty znacznik <" + tag + ">");
            if (s[i] == '/') { if (s.compare(i, 2, "/>") != 0) err("oczekiwano '/>'"); i += 2; return e; }
            if (s[i] == '>') { i++; break; }
            std::string an = name();
            ws();
            if (i >= s.size() || s[i] != '=') err("oczekiwano '=' po atrybucie " + an);
            i++;
            ws();
            if (i >= s.size() || (s[i] != '"' && s[i] != '\'')) err("wartość atrybutu musi być w cudzysłowie");
            char q = s[i++];
            size_t end = s.find(q, i);
            if (end == std::string::npos) err("niezamknięta wartość atrybutu");
            as<DictObj>(F(e, "attrib"))->set(mkStr(an), mkStr(xmlUnescape(I, s.substr(i, end - i))));
            i = end + 1;
        }
        std::string text;
        Value last;
        auto flush = [&]() {
            if (last.isNone()) F(e, "text") = mkStr(as<StrObj>(F(e, "text"))->s + text);
            else F(last, "tail") = mkStr(as<StrObj>(F(last, "tail"))->s + text);
            text.clear();
        };
        for (;;) {
            if (i >= s.size()) err("brak zamknięcia </" + tag + ">");
            if (s[i] != '<') {
                size_t e2 = s.find('<', i);
                if (e2 == std::string::npos) err("brak zamknięcia </" + tag + ">");
                text += xmlUnescape(I, s.substr(i, e2 - i));
                i = e2;
                continue;
            }
            if (s.compare(i, 9, "<![CDATA[") == 0) { size_t e2 = s.find("]]>", i); if (e2 == std::string::npos) err("niezamknięta sekcja CDATA"); text += s.substr(i + 9, e2 - i - 9); i = e2 + 3; continue; }
            if (s.compare(i, 4, "<!--") == 0) { size_t e2 = s.find("-->", i); if (e2 == std::string::npos) err("niezamknięty komentarz"); i = e2 + 3; continue; }
            if (s.compare(i, 2, "<?") == 0) { size_t e2 = s.find("?>", i); if (e2 == std::string::npos) err("niezamknięta instrukcja"); i = e2 + 2; continue; }
            if (s.compare(i, 2, "</") == 0) {
                i += 2;
                std::string close = name();
                if (close != tag) err("znacznik </" + close + "> nie pasuje do <" + tag + ">");
                ws();
                if (i >= s.size() || s[i] != '>') err("oczekiwano '>'");
                i++;
                flush();
                return e;
            }
            flush();
            last = element(depth + 1);
            as<ListObj>(F(e, "children"))->items.push_back(last);
        }
    }
};
void xmlWrite(Interp& I, const Value& e, std::string& out, int indent, int depth) {
    std::string pad = indent >= 0 ? std::string((size_t)(indent * depth), ' ') : "";
    const std::string& tag = as<StrObj>(F(e, "tag"))->s;
    out += pad + "<" + tag;
    as<DictObj>(F(e, "attrib"))->each([&](const Value& k, const Value& v) { out += " " + strOf(I, k) + "=\"" + xmlEscapeText(strOf(I, v), true) + "\""; });
    auto& kids = as<ListObj>(F(e, "children"))->items;
    std::string text = strOf(I, F(e, "text"));
    bool blankText = text.find_first_not_of(" \t\r\n") == std::string::npos;
    if (kids.empty() && text.empty()) { out += " />"; }
    else {
        out += ">";
        if (!(indent >= 0 && blankText)) out += xmlEscapeText(text, false);
        if (!kids.empty()) {
            for (auto& k : kids) {
                if (indent >= 0) out += "\n";
                xmlWrite(I, k, out, indent, depth + 1);
                std::string tail = strOf(I, F(k, "tail"));
                if (!(indent >= 0 && tail.find_first_not_of(" \t\r\n") == std::string::npos)) out += xmlEscapeText(tail, false);
            }
            if (indent >= 0) out += "\n" + pad;
        }
        out += "</" + tag + ">";
    }
}
Value xmlFromstring(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "fromstring");
    std::string src = strOf(I, a.pos[0]);
    Xml x{I, src};
    x.misc();
    Value root = x.element(0);
    x.misc();
    if (x.i < src.size()) x.err("nieoczekiwana treść po elemencie głównym");
    return root;
}
Value xmlParse(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "parse");
    std::string src;
    if (!readAllFile(strOf(I, a.pos[0]), src)) I.raise("FileNotFoundError", "xml.parse(): nie można otworzyć pliku '" + strOf(I, a.pos[0]) + "'");
    Args b;
    b.pos.push_back(mkStr(src));
    return xmlFromstring(I, Value(), b);
}
Value xmlTostring(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "tostring");
    if (!isKind(a.pos[0], Kind::Instance) || as<InstanceObj>(a.pos[0])->cls != g_elemCls) I.raise("TypeError", "tostring(): oczekiwano elementu XML");
    Value ind = kw(a, "indent");
    std::string out;
    if (I.truthy(kw(a, "declaration", Value::boolean(false)))) out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xmlWrite(I, a.pos[0], out, ind.isNone() ? -1 : (int)ind.i, 0);
    return mkStr(out);
}
Value elemCtor(Interp& I, Value, Args& a) {
    if (a.pos.empty()) I.raise("TypeError", "Element(znacznik, atrybuty = {}, text = \"\")");
    Value e = newElem(I, strOf(I, a.pos[0]));
    if (a.pos.size() > 1) { if (!isKind(a.pos[1], Kind::Dict)) I.raise("TypeError", "Element(): atrybuty muszą być słownikiem"); F(e, "attrib") = a.pos[1]; }
    for (auto& k : a.kw) {
        if (nameOf(k.first) == "text") F(e, "text") = mkStr(strOf(I, k.second));
        else as<DictObj>(F(e, "attrib"))->set(mkStr(nameOf(k.first)), mkStr(strOf(I, k.second)));
    }
    return e;
}
void xmlCollect(Interp& I, const Value& e, const std::vector<std::string>& path, size_t at, bool first, std::vector<Value>& out) {
    if (at >= path.size()) { out.push_back(e); return; }
    for (auto& k : as<ListObj>(F(e, "children"))->items) {
        if (first && !out.empty()) return;
        if (path[at] == "*" || as<StrObj>(F(k, "tag"))->s == path[at]) xmlCollect(I, k, path, at + 1, first, out);
    }
}
std::vector<Value> xmlFindPath(Interp& I, const Value& self, Args& a, const char* fn, bool first) {
    argCount(I, a, 1, 1, fn);
    std::string p = strOf(I, a.pos[0]);
    std::vector<Value> out;
    if (p.rfind(".//", 0) == 0) {   // potomkowie na dowolnej głębokości
        std::string tag = p.substr(3);
        std::function<void(const Value&)> walk = [&](const Value& e) {
            for (auto& k : as<ListObj>(F(e, "children"))->items) {
                if (first && !out.empty()) return;
                if (tag == "*" || as<StrObj>(F(k, "tag"))->s == tag) out.push_back(k);
                walk(k);
            }
        };
        walk(self);
        return out;
    }
    if (p.rfind("./", 0) == 0) p = p.substr(2);
    std::vector<std::string> path;
    size_t st = 0;
    for (;;) { size_t e = p.find('/', st); path.push_back(p.substr(st, e == std::string::npos ? e : e - st)); if (e == std::string::npos) break; st = e + 1; }
    xmlCollect(I, self, path, 0, first, out);
    return out;
}
Value elemFind(Interp& I, Value self, Args& a) { auto r = xmlFindPath(I, self, a, "find", true); return r.empty() ? Value() : r[0]; }
Value elemFindall(Interp& I, Value self, Args& a) { return mkList(xmlFindPath(I, self, a, "findall", false)); }
Value elemFindtext(Interp& I, Value self, Args& a) {
    Value d = a.pos.size() > 1 ? a.pos[1] : Value();
    Args b;
    b.pos.push_back(a.pos.at(0));
    auto r = xmlFindPath(I, self, b, "findtext", true);
    return r.empty() ? d : F(r[0], "text");
}
Value elemGet(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 2, "get");
    Value* v = as<DictObj>(F(self, "attrib"))->find(a.pos[0]);
    return v ? *v : (a.pos.size() > 1 ? a.pos[1] : Value());
}
Value elemSet(Interp& I, Value self, Args& a) { argCount(I, a, 2, 2, "set"); as<DictObj>(F(self, "attrib"))->set(a.pos[0], mkStr(strOf(I, a.pos[1]))); return Value(); }
Value elemAppend(Interp& I, Value self, Args& a) { argCount(I, a, 1, 1, "append"); as<ListObj>(F(self, "children"))->items.push_back(a.pos[0]); return Value(); }
Value elemRemove(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "remove");
    auto& kids = as<ListObj>(F(self, "children"))->items;
    for (size_t i = 0; i < kids.size(); i++) if (kids[i].o == a.pos[0].o) { kids.erase(kids.begin() + (std::ptrdiff_t)i); return Value(); }
    I.raise("ValueError", "remove(): element nie jest dzieckiem tego elementu");
}
Value elemIterAll(Interp& I, Value self, Args& a) {
    std::string tag = a.pos.empty() ? "*" : strOf(I, a.pos[0]);
    std::vector<Value> out;
    std::function<void(const Value&)> walk = [&](const Value& e) {
        if (tag == "*" || as<StrObj>(F(e, "tag"))->s == tag) out.push_back(e);
        for (auto& k : as<ListObj>(F(e, "children"))->items) walk(k);
    };
    walk(self);
    return mkList(out);
}
Value elemIter(Interp&, Value self, Args&) { return F(self, "children"); }
Value elemLen(Interp&, Value self, Args&) { return Value::integer((int64_t)as<ListObj>(F(self, "children"))->items.size()); }
Value elemGetitem(Interp& I, Value self, Args& a) { return I.getItem(F(self, "children"), a.pos.at(0)); }
Value elemRepr(Interp&, Value self, Args&) { return mkStr("<Element '" + as<StrObj>(F(self, "tag"))->s + "'>"); }
Value elemBool(Interp&, Value, Args&) { return Value::boolean(true); }
Value xmlSubElement(Interp& I, Value, Args& a) {
    if (a.pos.size() < 2) I.raise("TypeError", "SubElement(rodzic, znacznik, ...)");
    Value parent = a.pos[0];
    Args b;
    b.pos.assign(a.pos.begin() + 1, a.pos.end());
    b.kw = a.kw;
    Value e = elemCtor(I, Value(), b);
    as<ListObj>(F(parent, "children"))->items.push_back(e);
    return e;
}

// ======================================================================= pickle (serializacja binarna wartości Axiom)
void pkWrite(Interp& I, const Value& v, std::string& o, int depth) {
    if (depth > 1000) I.raise("RecursionError", "pickle: zbyt głębokie zagnieżdżenie (cykl?)");
    auto u = [&](uint64_t x) { while (x >= 0x80) { o += (char)(x | 0x80); x >>= 7; } o += (char)x; };
    auto str = [&](const std::string& s) { u(s.size()); o += s; };
    if (v.isNone()) { o += 'N'; return; }
    if (v.isBool()) { o += v.b ? 'T' : 'F'; return; }
    if (v.isInt()) { o += 'I'; u(((uint64_t)v.i << 1) ^ (uint64_t)(v.i >> 63)); return; }
    if (v.isFloat()) { o += 'D'; o.append((const char*)&v.f, 8); return; }
    switch (v.o->kind) {
        case Kind::Str: o += 'S'; str(as<StrObj>(v)->s); return;
        case Kind::Bytes: o += 'B'; str(as<BytesObj>(v)->data); return;
        case Kind::BigInt: o += 'G'; str(bigToString(v)); return;
        case Kind::Complex: o += 'C'; o.append((const char*)&as<ComplexObj>(v)->re, 8); o.append((const char*)&as<ComplexObj>(v)->im, 8); return;
        case Kind::List: case Kind::Tuple: {
            auto& items = v.o->kind == Kind::List ? as<ListObj>(v)->items : as<TupleObj>(v)->items;
            o += v.o->kind == Kind::List ? 'L' : 'U';
            u(items.size());
            for (auto& x : items) pkWrite(I, x, o, depth + 1);
            return;
        }
        case Kind::Dict: {
            o += 'M';
            u(as<DictObj>(v)->count);
            as<DictObj>(v)->each([&](const Value& k, const Value& x) { pkWrite(I, k, o, depth + 1); pkWrite(I, x, o, depth + 1); });
            return;
        }
        case Kind::Set: {
            o += 'E';
            u(as<SetObj>(v)->d.count);
            as<SetObj>(v)->d.each([&](const Value& k, const Value&) { pkWrite(I, k, o, depth + 1); });
            return;
        }
        case Kind::Matrix: {
            auto* m = as<MatrixObj>(v);
            if (!m->im.empty()) I.raise("TypeError", "pickle: macierze zespolone nie są jeszcze obsługiwane (zapisz real(A) i imag(A))");
            o += 'X';
            u((uint64_t)m->r); u((uint64_t)m->c);
            o += (char)(m->isBool ? 1 : 0);
            o.append((const char*)m->d.data(), m->d.size() * 8);
            return;
        }
        case Kind::Range: { auto* r = as<RangeObj>(v); o += 'R'; for (int64_t x : {r->start, r->stop, r->step}) u(((uint64_t)x << 1) ^ (uint64_t)(x >> 63)); return; }
        case Kind::Instance: {   // obiekt klasy użytkownika: nazwa klasy + pola (odtwarzany bez wywołania konstruktora)
            auto* inst = as<InstanceObj>(v);
            o += 'O';
            str(inst->cls->name);
            u(inst->fields.size());
            for (auto& f : inst->fields) { str(nameOf(f.first)); pkWrite(I, f.second, o, depth + 1); }
            return;
        }
        default: I.raise("TypeError", "pickle: nie można zapisać wartości typu '" + I.typeName(v) + "'");
    }
}
struct PkIn {
    Interp& I;
    const std::string& d;
    size_t p;
    Value classes;   // słownik: nazwa -> klasa (do odtwarzania obiektów)
    [[noreturn]] void bad() { I.raise("ValueError", "pickle: uszkodzone dane"); }
    uint64_t u() { uint64_t v = 0; int sh = 0; for (;;) { if (p >= d.size() || sh > 63) bad(); unsigned char c = (unsigned char)d[p++]; v |= (uint64_t)(c & 0x7f) << sh; if (!(c & 0x80)) return v; sh += 7; } }
    int64_t i() { uint64_t v = u(); return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }
    std::string str() { uint64_t n = u(); if (n > d.size() - p) bad(); std::string s = d.substr(p, (size_t)n); p += (size_t)n; return s; }
    double f() { if (d.size() - p < 8) bad(); double x; std::memcpy(&x, d.data() + p, 8); p += 8; return x; }
    Value read(int depth) {
        if (p >= d.size() || depth > 1000) bad();
        char t = d[p++];
        switch (t) {
            case 'N': return Value();
            case 'T': return Value::boolean(true);
            case 'F': return Value::boolean(false);
            case 'I': return Value::integer(i());
            case 'D': return Value::flt(f());
            case 'S': return mkStr(str());
            case 'B': return mkBytes(str());
            case 'G': { std::string s = str(); bool neg = !s.empty() && s[0] == '-'; Value v = parseBigInt(neg ? s.substr(1) : s, 10); return neg ? bigNeg(v) : v; }
            case 'C': { double re = f(), im = f(); return mkComplex(re, im); }
            case 'L': case 'U': {
                uint64_t n = u();
                if (n > d.size()) bad();
                std::vector<Value> items;
                for (uint64_t k = 0; k < n; k++) items.push_back(read(depth + 1));
                return t == 'L' ? mkList(items) : mkTuple(items);
            }
            case 'M': { uint64_t n = u(); if (n > d.size()) bad(); Value m = mkDict(); for (uint64_t k = 0; k < n; k++) { Value key = read(depth + 1); as<DictObj>(m)->set(key, read(depth + 1)); } return m; }
            case 'E': { uint64_t n = u(); if (n > d.size()) bad(); auto s = std::make_shared<SetObj>(); for (uint64_t k = 0; k < n; k++) s->d.set(read(depth + 1), Value()); return Value::obj(s); }
            case 'X': {
                uint64_t r = u(), c = u();
                if (p >= d.size()) bad();
                bool isBool = d[p++] != 0;
                if (r * c > (d.size() - p) / 8) bad();
                Value m = mkMatrix((int64_t)r, (int64_t)c, 0);
                std::memcpy(as<MatrixObj>(m)->d.data(), d.data() + p, (size_t)(r * c * 8));
                as<MatrixObj>(m)->isBool = isBool;
                p += (size_t)(r * c * 8);
                return m;
            }
            case 'R': { int64_t a = i(), b = i(), c = i(); return Value::obj(std::make_shared<RangeObj>(a, b, c)); }
            case 'O': {
                std::string cn = str();
                uint64_t n = u();
                if (n > d.size()) bad();
                Value cls;
                if (isKind(classes, Kind::Dict)) if (Value* c = as<DictObj>(classes)->find(mkStr(cn))) cls = *c;
                if (cls.isNone()) if (Var* v = I.builtins->find(intern(cn))) cls = v->v;
                if (cls.isNone()) for (auto& m : I.modules) {
                    if (!isKind(m.second, Kind::Module) || !as<ModuleObj>(m.second)->env) continue;
                    if (Var* v = as<ModuleObj>(m.second)->env->find(intern(cn))) if (isKind(v->v, Kind::Class)) { cls = v->v; break; }
                }
                if (!isKind(cls, Kind::Class)) I.raise("ValueError", "pickle: nieznana klasa '" + cn + "' (podaj ją w argumencie classes = {\"" + cn + "\": Klasa})");
                auto inst = std::make_shared<InstanceObj>(as<ClassObj>(cls), cls.o);
                for (uint64_t k = 0; k < n; k++) { std::string fnm = str(); inst->fields.emplace_back(intern(fnm), read(depth + 1)); }
                return Value::obj(inst);
            }
            default: bad();
        }
    }
};
const char kPkMagic[] = "AXPK1";
Value pkDumps(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "dumps");
    std::string o(kPkMagic, 5);
    pkWrite(I, a.pos[0], o, 0);
    return mkBytes(o);
}
Value pkLoadsData(Interp& I, const std::string& d, const Value& classes) {
    if (d.size() < 5 || d.compare(0, 5, kPkMagic) != 0) I.raise("ValueError", "pickle: to nie są dane zapisane przez pickle.dumps");
    PkIn in{I, d, 5, classes};
    Value v = in.read(0);
    if (in.p != d.size()) in.bad();
    return v;
}
Value pkLoads(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "loads"); return pkLoadsData(I, dataOf(I, a.pos[0], "loads"), kw(a, "classes")); }
Value pkDump(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "dump");
    std::string o(kPkMagic, 5);
    pkWrite(I, a.pos[0], o, 0);
    if (isKind(a.pos[1], Kind::Str)) { if (!writeAllFile(as<StrObj>(a.pos[1])->s, o)) I.raise("OSError", "pickle.dump(): nie można zapisać pliku"); return Value(); }
    Args b;
    b.pos.push_back(mkBytes(o));
    I.callMethod(a.pos[1], intern("write"), b);
    return Value();
}
Value pkLoad(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "load");
    std::string d;
    if (isKind(a.pos[0], Kind::Str)) {
        std::FILE* f = openFileUtf8(as<StrObj>(a.pos[0])->s, "rb");
        if (!f) I.raise("FileNotFoundError", "pickle.load(): nie można otworzyć pliku '" + as<StrObj>(a.pos[0])->s + "'");
        char buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) d.append(buf, n);
        std::fclose(f);
    } else {
        Args b;
        d = dataOf(I, I.callMethod(a.pos[0], intern("read"), b), "load");
    }
    return pkLoadsData(I, d, kw(a, "classes"));
}

} // namespace

std::string secureRandomBytes(size_t n) { return randomBytes(n); }

// Dodatkowe funkcje w modułach wbudowanych (wywoływane przy pierwszym imporcie modułu).
void extendNativeModule(Interp& I, const std::string& name, const Value& mod) {
    if (!isKind(mod, Kind::Module)) return;
    auto add = [](const Value& m, const char* n, NativeFn f) {
        auto* mo = as<ModuleObj>(m);
        if (!mo->natives.count(intern(n))) mo->natives[intern(n)] = mkBuiltin(n, f);
    };
    auto extendPath = [&](const Value& pm) {
        add(pm, "split", pSplit); add(pm, "normpath", pNormpath); add(pm, "isabs", pIsabs); add(pm, "relpath", pRelpath);
        add(pm, "expanduser", pExpanduser); add(pm, "realpath", pRealpath); add(pm, "islink", pIslink);
    };
    if (name == "os") {
        if (!g_statCls) g_statCls = nativeClass(I, "stat_result", nullptr, {});
        add(mod, "getpid", osGetpid); add(mod, "urandom", osUrandom); add(mod, "stat", osStat);
        auto it = as<ModuleObj>(mod)->natives.find(intern("path"));
        if (it != as<ModuleObj>(mod)->natives.end() && isKind(it->second, Kind::Module)) extendPath(it->second);
    } else if (name == "os.path") {
        extendPath(mod);
    } else if (name == "time") {
        add(mod, "strftime", tStrftime); add(mod, "time_ns", tTimeNs); add(mod, "process_time", tProcessTime); add(mod, "ctime", tCtime);
        add(mod, "localtime", tLocaltime);
    }
}

Value stdlib2Module(Interp& I, const std::string& name) {
    if (name == "secrets") {
        return module("secrets", {{"token_bytes", fn("token_bytes", secTokenBytes)}, {"token_hex", fn("token_hex", secTokenHex)},
                                  {"token_urlsafe", fn("token_urlsafe", secTokenUrlsafe)}, {"randbelow", fn("randbelow", secRandbelow)},
                                  {"choice", fn("choice", secChoice)}, {"compare_digest", fn("compare_digest", secCompare)}});
    }
    if (name == "hmac") {
        return module("hmac", {{"digest", fn("digest", hmacDigestFn)}, {"hexdigest", fn("hexdigest", hmacHexFn)},
                               {"compare_digest", fn("compare_digest", secCompare)}});
    }
    if (name == "struct") {
        return module("struct", {{"pack", fn("pack", structPack)}, {"unpack", fn("unpack", structUnpack)}, {"calcsize", fn("calcsize", structCalcsize)}});
    }
    if (name == "toml" || name == "tomllib") {
        return module("toml", {{"loads", fn("loads", tomlLoads)}, {"load", fn("load", tomlLoad)}, {"dumps", fn("dumps", tomlDumps)},
                               {"dump", fn("dump", tomlDump)}});
    }
    if (name == "xml") {
        if (!g_elemCls)
            g_elemCls = nativeClass(I, "Element", elemCtor, {{"find", elemFind}, {"findall", elemFindall}, {"findtext", elemFindtext},
                                                             {"get", elemGet}, {"set", elemSet}, {"append", elemAppend}, {"remove", elemRemove},
                                                             {"iter", elemIterAll}, {"__iter__", elemIter}, {"__len__", elemLen},
                                                             {"__getitem__", elemGetitem}, {"__repr__", elemRepr}, {"__bool__", elemBool}});
        return module("xml", {{"fromstring", fn("fromstring", xmlFromstring)}, {"parse", fn("parse", xmlParse)},
                              {"tostring", fn("tostring", xmlTostring)}, {"Element", classVal(I, g_elemCls)},
                              {"SubElement", fn("SubElement", xmlSubElement)}});
    }
    {
        Value v = compressModule(I, name);
        if (!v.isNone()) return v;
        if (name == "reflect") return reflectModule(I);
        v = netModule(I, name);
        if (!v.isNone()) return v;
        v = sqliteModule(I, name);
        if (!v.isNone()) return v;
    }
    if (name == "pickle" || name == "serializacja") {
        return module("pickle", {{"dumps", fn("dumps", pkDumps)}, {"loads", fn("loads", pkLoads)}, {"dump", fn("dump", pkDump)},
                                 {"load", fn("load", pkLoad)}});
    }
    return Value();
}

// TOML dla narzędzi (menedżer pakietów)
Value tomlParseText(Interp& I, const std::string& src) { Toml t{I, src}; return t.parse(); }
std::string tomlDumpText(Interp& I, const Value& d) { std::string out; tomlTable(I, d, "", out); return out; }

} // namespace ax
