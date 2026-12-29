// Axiom — sieć: moduł socket (TCP / UDP), klient HTTP(S) i prosty serwer HTTP (moduł http).
// Operacje na gniazdach współpracują z planistą zadań: gdy działają inne zadania, oczekiwanie na dane
// oddaje im sterowanie (serwer i klient mogą działać w jednym programie).
#include "native.h"
#include "tools.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")
using sock_t = SOCKET;
#define AX_BADSOCK INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using sock_t = int;
#define AX_BADSOCK (-1)
#endif

namespace ax {

using namespace nat;

namespace {

double nowS() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

void netInit() {
#ifdef _WIN32
    static bool done = false;
    if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = true; }
#endif
}
void closeSock(sock_t s) {
#ifdef _WIN32
    closesocket(s);
#else
    ::close(s);
#endif
}
std::string sockError() {
#ifdef _WIN32
    int e = WSAGetLastError();
    char buf[256] = "";
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, (DWORD)e, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), buf, sizeof buf, nullptr);
    std::string s = buf;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s.empty() ? "błąd " + std::to_string(e) : s + " (" + std::to_string(e) + ")";
#else
    return std::strerror(errno);
#endif
}
// 1 = gotowe, 0 = upłynął czas
int selectOne(sock_t s, bool forWrite, double seconds) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval tv;
    tv.tv_sec = (long)seconds;
    tv.tv_usec = (long)((seconds - (double)(long)seconds) * 1e6);
    int r = select((int)s + 1, forWrite ? nullptr : &set, forWrite ? &set : nullptr, nullptr, seconds < 0 ? nullptr : &tv);
    return r > 0 ? 1 : 0;
}
// Czeka, aż gniazdo będzie gotowe; inne zadania działają w tym czasie. timeout < 0 = bez limitu.
void waitSock(Interp& I, sock_t s, bool forWrite, double timeout, const char* what) {
    if (!schedActive()) {
        if (!selectOne(s, forWrite, timeout)) I.raise("TimeoutError", std::string(what) + ": upłynął limit czasu");
        return;
    }
    double until = timeout < 0 ? 0 : nowS() + timeout;
    for (;;) {
        if (selectOne(s, forWrite, 0)) return;
        if (until > 0 && nowS() >= until) I.raise("TimeoutError", std::string(what) + ": upłynął limit czasu");
        double wake = nowS() + 0.002;
        schedWait(I, [wake] { return nowS() >= wake; }, wake);
    }
}

// ======================================================================= socket
ClassObj* g_sockCls;
sock_t handleOf(Interp& I, const Value& self) {
    Value& h = F(self, "__uchwyt__");
    if (h.isNone()) I.raise("OSError", "gniazdo jest zamknięte");
    return (sock_t)h.i;
}
double timeoutOf(const Value& self) { Value& t = F(self, "__limit__"); return t.isNone() ? -1.0 : t.num(); }
Value wrapSock(Interp& I, sock_t s, int type) {
    Value v = newInst(I, g_sockCls);
    F(v, "__uchwyt__") = Value::integer((int64_t)s);
    F(v, "__limit__") = Value();
    F(v, "type") = Value::integer(type);
    return v;
}
Value sockCtor(Interp& I, Value, Args& a) {
    netInit();
    int family = a.pos.size() > 0 ? (int)argInt(I, a, 0, "socket") : AF_INET;
    int type = a.pos.size() > 1 ? (int)argInt(I, a, 1, "socket") : SOCK_STREAM;
    sock_t s = ::socket(family, type, 0);
    if (s == AX_BADSOCK) I.raise("OSError", "socket(): " + sockError());
    return wrapSock(I, s, type);
}
bool resolve(Interp& I, const Value& addr, sockaddr_in& out, const char* what) {
    if (!isKind(addr, Kind::Tuple) || as<TupleObj>(addr)->items.size() != 2) I.raise("TypeError", std::string(what) + ": adres musi być krotką (host, port)");
    std::string host = strOf(I, as<TupleObj>(addr)->items[0]);
    int64_t port = as<TupleObj>(addr)->items[1].i;
    std::memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;
    out.sin_port = htons((uint16_t)port);
    if (host.empty() || host == "0.0.0.0") { out.sin_addr.s_addr = htonl(INADDR_ANY); return true; }
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) I.raise("OSError", std::string(what) + ": nie można rozwiązać nazwy '" + host + "'");
    out.sin_addr = ((sockaddr_in*)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}
Value addrTuple(const sockaddr_in& sa) {
    char buf[64] = "";
    inet_ntop(AF_INET, (void*)&sa.sin_addr, buf, sizeof buf);
    return mkTuple({mkStr(buf), Value::integer(ntohs(sa.sin_port))});
}
Value sockConnect(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "connect");
    sockaddr_in sa;
    resolve(I, a.pos[0], sa, "connect()");
    if (::connect(handleOf(I, self), (sockaddr*)&sa, sizeof sa) != 0) I.raise("ConnectionError", "connect(): " + sockError());
    return Value();
}
Value sockBind(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "bind");
    sockaddr_in sa;
    resolve(I, a.pos[0], sa, "bind()");
    int yes = 1;
    setsockopt(handleOf(I, self), SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof yes);
    if (::bind(handleOf(I, self), (sockaddr*)&sa, sizeof sa) != 0) I.raise("OSError", "bind(): " + sockError());
    return Value();
}
Value sockListen(Interp& I, Value self, Args& a) {
    if (::listen(handleOf(I, self), a.pos.empty() ? 16 : (int)argInt(I, a, 0, "listen")) != 0) I.raise("OSError", "listen(): " + sockError());
    return Value();
}
Value sockAccept(Interp& I, Value self, Args&) {
    sock_t s = handleOf(I, self);
    waitSock(I, s, false, timeoutOf(self), "accept()");
    sockaddr_in sa;
    socklen_t len = sizeof sa;
    sock_t c = ::accept(s, (sockaddr*)&sa, &len);
    if (c == AX_BADSOCK) I.raise("OSError", "accept(): " + sockError());
    return mkTuple({wrapSock(I, c, SOCK_STREAM), addrTuple(sa)});
}
Value sockSend(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "send");
    const std::string& d = dataOf(I, a.pos[0], "send");
    sock_t s = handleOf(I, self);
    size_t sent = 0;
    while (sent < d.size()) {
        waitSock(I, s, true, timeoutOf(self), "send()");
        int n = (int)::send(s, d.data() + sent, (int)std::min<size_t>(d.size() - sent, 1 << 20), 0);
        if (n <= 0) I.raise("ConnectionError", "send(): " + sockError());
        sent += (size_t)n;
    }
    return Value::integer((int64_t)sent);
}
Value sockRecv(Interp& I, Value self, Args& a) {
    int64_t n = a.pos.empty() ? 65536 : argInt(I, a, 0, "recv");
    sock_t s = handleOf(I, self);
    waitSock(I, s, false, timeoutOf(self), "recv()");
    std::string buf((size_t)std::max<int64_t>(n, 1), '\0');
    int got = (int)::recv(s, &buf[0], (int)buf.size(), 0);
    if (got < 0) I.raise("ConnectionError", "recv(): " + sockError());
    buf.resize((size_t)got);
    return mkBytes(buf);
}
Value sockSendto(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "sendto");
    const std::string& d = dataOf(I, a.pos[0], "sendto");
    sockaddr_in sa;
    resolve(I, a.pos[1], sa, "sendto()");
    int n = (int)::sendto(handleOf(I, self), d.data(), (int)d.size(), 0, (sockaddr*)&sa, sizeof sa);
    if (n < 0) I.raise("OSError", "sendto(): " + sockError());
    return Value::integer(n);
}
Value sockRecvfrom(Interp& I, Value self, Args& a) {
    int64_t n = a.pos.empty() ? 65536 : argInt(I, a, 0, "recvfrom");
    sock_t s = handleOf(I, self);
    waitSock(I, s, false, timeoutOf(self), "recvfrom()");
    std::string buf((size_t)std::max<int64_t>(n, 1), '\0');
    sockaddr_in sa;
    socklen_t len = sizeof sa;
    int got = (int)::recvfrom(s, &buf[0], (int)buf.size(), 0, (sockaddr*)&sa, &len);
    if (got < 0) I.raise("OSError", "recvfrom(): " + sockError());
    buf.resize((size_t)got);
    return mkTuple({mkBytes(buf), addrTuple(sa)});
}
Value sockClose(Interp&, Value self, Args&) {
    Value& h = F(self, "__uchwyt__");
    if (!h.isNone()) { closeSock((sock_t)h.i); h = Value(); }
    return Value();
}
Value sockSettimeout(Interp& I, Value self, Args& a) { argCount(I, a, 1, 1, "settimeout"); F(self, "__limit__") = a.pos[0]; return Value(); }
Value sockGetsockname(Interp& I, Value self, Args&) {
    sockaddr_in sa;
    socklen_t len = sizeof sa;
    if (getsockname(handleOf(I, self), (sockaddr*)&sa, &len) != 0) I.raise("OSError", "getsockname(): " + sockError());
    return addrTuple(sa);
}
Value sockEnter(Interp&, Value self, Args&) { return self; }
Value sockExit(Interp& I, Value self, Args& a) { sockClose(I, self, a); return Value::boolean(false); }
Value sockCreateConnection(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "create_connection");
    Args none;
    Value s = sockCtor(I, Value(), none);
    if (a.pos.size() > 1) F(s, "__limit__") = a.pos[1];
    Args b;
    b.pos.push_back(a.pos[0]);
    try { sockConnect(I, s, b); } catch (...) { sockClose(I, s, none); throw; }
    return s;
}
Value sockGethostbyname(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "gethostbyname");
    netInit();
    sockaddr_in sa;
    resolve(I, mkTuple({a.pos[0], Value::integer(0)}), sa, "gethostbyname()");
    return as<TupleObj>(addrTuple(sa))->items[0];
}
Value sockGethostname(Interp&, Value, Args&) {
    netInit();
    char buf[256] = "";
    gethostname(buf, sizeof buf);
    return mkStr(buf);
}

// ======================================================================= HTTP: wspólne
struct Url { std::string scheme, host, path; int port = 0; };
Url parseUrl(Interp& I, const std::string& u) {
    Url r;
    size_t p = u.find("://");
    if (p == std::string::npos) I.raise("ValueError", "nieprawidłowy adres URL (brak http:// lub https://): '" + u + "'");
    r.scheme = strLower(u.substr(0, p));
    if (r.scheme != "http" && r.scheme != "https") I.raise("ValueError", "nieobsługiwany protokół '" + r.scheme + "'");
    size_t hs = p + 3, he = u.find_first_of("/?#", hs);
    std::string hostport = u.substr(hs, he == std::string::npos ? std::string::npos : he - hs);
    size_t at = hostport.rfind('@');
    if (at != std::string::npos) hostport = hostport.substr(at + 1);
    size_t colon = hostport.rfind(':');
    r.port = r.scheme == "https" ? 443 : 80;
    if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
        r.port = std::atoi(hostport.c_str() + colon + 1);
        hostport = hostport.substr(0, colon);
    }
    r.host = hostport;
    r.path = he == std::string::npos ? "/" : u.substr(he);
    if (r.path[0] != '/') r.path = "/" + r.path;
    size_t frag = r.path.find('#');
    if (frag != std::string::npos) r.path.resize(frag);
    if (r.host.empty()) I.raise("ValueError", "nieprawidłowy adres URL (brak hosta): '" + u + "'");
    return r;
}
std::string urlEncode(const std::string& s, bool plusSpace, const std::string& safe = "") {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if ((c < 128 && std::isalnum(c)) || c == '-' || c == '_' || c == '.' || c == '~' || (c < 128 && safe.find((char)c) != std::string::npos)) o += (char)c;
        else if (c == ' ' && plusSpace) o += '+';
        else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
    }
    return o;
}
std::string urlDecode(const std::string& s, bool plusSpace) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2])) {
            o += (char)std::stoi(s.substr(i + 1, 2), nullptr, 16);
            i += 2;
        } else if (s[i] == '+' && plusSpace) o += ' ';
        else o += s[i];
    }
    return o;
}
Value parseQuery(const std::string& q) {
    Value d = mkDict();
    size_t st = 0;
    while (st < q.size()) {
        size_t e = q.find('&', st);
        if (e == std::string::npos) e = q.size();
        std::string part = q.substr(st, e - st);
        size_t eq = part.find('=');
        if (!part.empty()) as<DictObj>(d)->set(mkStr(urlDecode(part.substr(0, eq), true)), mkStr(eq == std::string::npos ? "" : urlDecode(part.substr(eq + 1), true)));
        st = e + 1;
    }
    return d;
}
std::string encodeQuery(Interp& I, const Value& d) {
    std::string o;
    as<DictObj>(d)->each([&](const Value& k, const Value& v) {
        if (!o.empty()) o += '&';
        o += urlEncode(strOf(I, k), true) + "=" + urlEncode(strOf(I, v), true);
    });
    return o;
}
struct HttpResult { int status = 0; std::string reason, body, url; std::vector<std::pair<std::string, std::string>> headers; };

ClassObj *g_respCls, *g_reqCls;
Value jsonLoads(Interp& I, const std::string& text) {
    Value js = I.importModule("json", 0);
    return I.call1(I.getAttr(js, intern("loads")), mkStr(text));
}
std::string jsonDumps(Interp& I, const Value& v) {
    Value js = I.importModule("json", 0);
    return strOf(I, I.call1(I.getAttr(js, intern("dumps")), v));
}
Value makeResponse(Interp& I, const HttpResult& r) {
    Value v = newInst(I, g_respCls);
    F(v, "status") = Value::integer(r.status);
    F(v, "status_code") = Value::integer(r.status);
    F(v, "reason") = mkStr(r.reason);
    F(v, "ok") = Value::boolean(r.status >= 200 && r.status < 400);
    F(v, "url") = mkStr(r.url);
    Value h = mkDict();
    for (auto& kv : r.headers) as<DictObj>(h)->set(mkStr(strLower(kv.first)), mkStr(kv.second));
    F(v, "headers") = h;
    F(v, "content") = mkBytes(r.body);
    F(v, "text") = mkStr(r.body);
    return v;
}
Value respJson(Interp& I, Value self, Args&) { return jsonLoads(I, as<StrObj>(F(self, "text"))->s); }
Value respRaise(Interp& I, Value self, Args&) {
    int64_t st = F(self, "status").i;
    if (st >= 400) I.raise("ConnectionError", "HTTP " + std::to_string(st) + " " + as<StrObj>(F(self, "reason"))->s + " (" + as<StrObj>(F(self, "url"))->s + ")");
    return self;
}
Value respRepr(Interp&, Value self, Args&) { return mkStr("<Response [" + std::to_string(F(self, "status").i) + "]>"); }

// ---------------------------------------------------------------- klient: zwykłe HTTP na gniazdach
void parseHead(const std::string& head, HttpResult& r) {
    size_t eol = head.find("\r\n");
    std::string status = head.substr(0, eol);
    size_t sp = status.find(' ');
    if (sp != std::string::npos) {
        r.status = std::atoi(status.c_str() + sp + 1);
        size_t sp2 = status.find(' ', sp + 1);
        if (sp2 != std::string::npos) r.reason = status.substr(sp2 + 1);
    }
    size_t pos = eol == std::string::npos ? head.size() : eol + 2;
    while (pos < head.size()) {
        size_t e = head.find("\r\n", pos);
        if (e == std::string::npos) e = head.size();
        std::string line = head.substr(pos, e - pos);
        size_t c = line.find(':');
        if (c != std::string::npos) {
            std::string v = line.substr(c + 1);
            while (!v.empty() && v[0] == ' ') v.erase(0, 1);
            r.headers.push_back({line.substr(0, c), v});
        }
        pos = e + 2;
    }
}
std::string headerOf(const HttpResult& r, const std::string& name) {
    for (auto& kv : r.headers) if (strLower(kv.first) == name) return kv.second;
    return "";
}
std::string dechunk(const std::string& b) {
    std::string out;
    size_t p = 0;
    while (p < b.size()) {
        size_t e = b.find("\r\n", p);
        if (e == std::string::npos) break;
        size_t n = (size_t)std::strtoul(b.substr(p, e - p).c_str(), nullptr, 16);
        if (n == 0) break;
        out += b.substr(e + 2, n);
        p = e + 2 + n + 2;
    }
    return out;
}
HttpResult plainRequest(Interp& I, const Url& u, const std::string& method, const std::vector<std::pair<std::string, std::string>>& headers,
                        const std::string& body, double timeout) {
    netInit();
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(u.host.c_str(), std::to_string(u.port).c_str(), &hints, &res) != 0 || !res)
        I.raise("ConnectionError", "nie można rozwiązać nazwy hosta '" + u.host + "'");
    sock_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == AX_BADSOCK) { freeaddrinfo(res); I.raise("OSError", "socket(): " + sockError()); }
    int rc = ::connect(s, res->ai_addr, (int)res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0) { std::string e = sockError(); closeSock(s); I.raise("ConnectionError", "nie można połączyć z " + u.host + ":" + std::to_string(u.port) + ": " + e); }
    std::string req = method + " " + u.path + " HTTP/1.1\r\nHost: " + u.host + (u.port != 80 ? ":" + std::to_string(u.port) : "") + "\r\nConnection: close\r\n";
    bool hasUA = false, hasLen = false;
    for (auto& h : headers) {
        req += h.first + ": " + h.second + "\r\n";
        if (strLower(h.first) == "user-agent") hasUA = true;
        if (strLower(h.first) == "content-length") hasLen = true;
    }
    if (!hasUA) req += "User-Agent: axiom-http/1.0\r\n";
    if (!hasLen && (!body.empty() || method == "POST" || method == "PUT" || method == "PATCH")) req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n" + body;
    std::string data;
    try {
        size_t sent = 0;
        while (sent < req.size()) {
            waitSock(I, s, true, timeout, "HTTP");
            int n = (int)::send(s, req.data() + sent, (int)(req.size() - sent), 0);
            if (n <= 0) I.raise("ConnectionError", "błąd wysyłania żądania: " + sockError());
            sent += (size_t)n;
        }
        char buf[16384];
        for (;;) {
            waitSock(I, s, false, timeout, "HTTP");
            int n = (int)::recv(s, buf, sizeof buf, 0);
            if (n < 0) I.raise("ConnectionError", "błąd odbioru odpowiedzi: " + sockError());
            if (n == 0) break;
            data.append(buf, (size_t)n);
            // koniec bez czekania na zamknięcie połączenia, gdy znamy długość treści
            size_t he = data.find("\r\n\r\n");
            if (he != std::string::npos) {
                HttpResult tmp;
                parseHead(data.substr(0, he), tmp);
                std::string cl = headerOf(tmp, "content-length");
                if (!cl.empty() && data.size() >= he + 4 + (size_t)std::strtoull(cl.c_str(), nullptr, 10)) break;
                if (method == "HEAD" || tmp.status == 204 || tmp.status == 304) break;
                if (strLower(headerOf(tmp, "transfer-encoding")).find("chunked") != std::string::npos && data.size() >= 5 && data.compare(data.size() - 5, 5, "0\r\n\r\n") == 0) break;
            }
        }
    } catch (...) { closeSock(s); throw; }
    closeSock(s);
    HttpResult r;
    size_t he = data.find("\r\n\r\n");
    if (he == std::string::npos) I.raise("ConnectionError", "nieprawidłowa odpowiedź HTTP z " + u.host);
    parseHead(data.substr(0, he), r);
    r.body = data.substr(he + 4);
    if (strLower(headerOf(r, "transfer-encoding")).find("chunked") != std::string::npos) r.body = dechunk(r.body);
    else {
        std::string cl = headerOf(r, "content-length");
        if (!cl.empty()) r.body.resize(std::min(r.body.size(), (size_t)std::strtoull(cl.c_str(), nullptr, 10)));
    }
    return r;
}

// ---------------------------------------------------------------- klient: HTTPS
#ifdef _WIN32
std::wstring widenN(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
std::string narrowN(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
HttpResult secureRequest(Interp& I, const Url& u, const std::string& method, const std::vector<std::pair<std::string, std::string>>& headers,
                         const std::string& body, double timeout) {
    HttpResult r;
    HINTERNET ses = WinHttpOpen(L"axiom-http/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) I.raise("OSError", "WinHTTP: nie można utworzyć sesji");
    int ms = timeout < 0 ? 0 : (int)(timeout * 1000);
    WinHttpSetTimeouts(ses, ms, ms, ms, ms);
    HINTERNET con = WinHttpConnect(ses, widenN(u.host).c_str(), (INTERNET_PORT)u.port, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, widenN(method).c_str(), widenN(u.path).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             u.scheme == "https" ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    auto fail = [&](const char* what) {
        DWORD e = GetLastError();
        if (req) WinHttpCloseHandle(req);
        if (con) WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        const char* cls = e == ERROR_WINHTTP_TIMEOUT ? "TimeoutError" : "ConnectionError";
        I.raise(cls, std::string(what) + " " + u.host + " (błąd WinHTTP " + std::to_string(e) + ")");
    };
    if (!req) fail("nie można połączyć z");
    DWORD noRedirect = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &noRedirect, sizeof noRedirect);
    std::wstring hdr;
    for (auto& h : headers) hdr += widenN(h.first + ": " + h.second + "\r\n");
    if (!WinHttpSendRequest(req, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(), hdr.empty() ? 0 : (DWORD)-1L,
                            body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0)) fail("błąd wysyłania żądania do");
    if (!WinHttpReceiveResponse(req, nullptr)) fail("brak odpowiedzi z");
    DWORD status = 0, len = sizeof status;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
    r.status = (int)status;
    DWORD hsize = 0;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &hsize, WINHTTP_NO_HEADER_INDEX);
    if (hsize) {
        std::wstring raw(hsize / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &raw[0], &hsize, WINHTTP_NO_HEADER_INDEX)) {
            raw.resize(hsize / sizeof(wchar_t));
            HttpResult tmp;
            parseHead(narrowN(raw), tmp);
            r.headers = tmp.headers;
            r.reason = tmp.reason;
        }
    }
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) fail("błąd odbioru danych z");
        if (!avail) break;
        std::string chunk(avail, '\0');
        DWORD got = 0;
        if (!WinHttpReadData(req, &chunk[0], avail, &got)) fail("błąd odbioru danych z");
        r.body.append(chunk.data(), got);
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return r;
}
#else
// POSIX: HTTPS przez program curl (TLS zapewnia system)
HttpResult secureRequest(Interp& I, const Url& u, const std::string& method, const std::vector<std::pair<std::string, std::string>>& headers,
                         const std::string& body, double timeout) {
    auto quote = [](const std::string& s) { std::string o = "'"; for (char c : s) { if (c == '\'') o += "'\\''"; else o += c; } return o + "'"; };
    std::string tmpBody;
    std::string cmd = "curl -sS -i -X " + quote(method);
    if (timeout >= 0) cmd += " --max-time " + std::to_string((int)std::max(1.0, timeout));
    for (auto& h : headers) cmd += " -H " + quote(h.first + ": " + h.second);
    if (!body.empty()) {
        char name[] = "/tmp/axiom_http_XXXXXX";       // mkstemp: nowy plik, dostępny tylko dla właściciela
        const int fd = mkstemp(name);
        if (fd < 0) I.raise("OSError", "nie można zapisać pliku tymczasowego");
        tmpBody = name;
        size_t done = 0;
        while (done < body.size()) {
            const ssize_t w = write(fd, body.data() + done, body.size() - done);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            done += (size_t)w;
        }
        close(fd);
        if (done < body.size()) { std::remove(tmpBody.c_str()); I.raise("OSError", "nie można zapisać pliku tymczasowego"); }
        cmd += " --data-binary @" + quote(tmpBody);
    }
    cmd += " " + quote(u.scheme + "://" + u.host + ":" + std::to_string(u.port) + u.path) + " 2>/dev/null";
    std::FILE* p = popen(cmd.c_str(), "r");
    if (!p) I.raise("OSError", "HTTPS wymaga programu curl");
    std::string data;
    char buf[16384];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) data.append(buf, n);
    int rc = pclose(p);
    if (!tmpBody.empty()) std::remove(tmpBody.c_str());
    if (rc != 0 || data.empty()) I.raise("ConnectionError", "żądanie HTTPS do " + u.host + " nie powiodło się (curl, kod " + std::to_string(rc) + ")");
    HttpResult r;
    size_t he;
    while ((he = data.find("\r\n\r\n")) != std::string::npos) {
        r = HttpResult();
        parseHead(data.substr(0, he), r);
        data = data.substr(he + 4);
        if (r.status != 100) break;
    }
    r.body = data;
    return r;
}
#endif

Value doRequest(Interp& I, const std::string& methodIn, Args& a, size_t urlPos) {
    if (a.pos.size() <= urlPos) I.raise("TypeError", "brak adresu URL");
    std::string method = strUpper(methodIn), url = strOf(I, a.pos[urlPos]);
    std::vector<std::pair<std::string, std::string>> headers;
    Value hv = kw(a, "headers");
    if (isKind(hv, Kind::Dict)) as<DictObj>(hv)->each([&](const Value& k, const Value& v) { headers.push_back({strOf(I, k), strOf(I, v)}); });
    Value params = kw(a, "params");
    if (isKind(params, Kind::Dict) && as<DictObj>(params)->count) url += (url.find('?') == std::string::npos ? "?" : "&") + encodeQuery(I, params);
    std::string body;
    auto hasHeader = [&](const char* n) { for (auto& h : headers) if (strLower(h.first) == n) return true; return false; };
    Value jv = kw(a, "json"), dv = a.pos.size() > urlPos + 1 ? a.pos[urlPos + 1] : kw(a, "data");
    if (!jv.isNone()) {
        body = jsonDumps(I, jv);
        if (!hasHeader("content-type")) headers.push_back({"Content-Type", "application/json; charset=utf-8"});
    } else if (isKind(dv, Kind::Dict)) {
        body = encodeQuery(I, dv);
        if (!hasHeader("content-type")) headers.push_back({"Content-Type", "application/x-www-form-urlencoded"});
    } else if (!dv.isNone()) body = dataOf(I, dv, "http");
    Value tv = kw(a, "timeout", Value::flt(30));
    double timeout = tv.isNone() ? -1 : tv.num();
    bool follow = I.truthy(kw(a, "allow_redirects", Value::boolean(true)));
    HttpResult r;
    for (int hop = 0; hop < 10; hop++) {
        Url u = parseUrl(I, url);
        r = u.scheme == "https" ? secureRequest(I, u, method, headers, body, timeout) : plainRequest(I, u, method, headers, body, timeout);
        r.url = url;
        std::string loc = headerOf(r, "location");
        if (!follow || loc.empty() || r.status < 300 || r.status >= 400 || r.status == 304) break;
        if (loc.find("://") == std::string::npos) loc = u.scheme + "://" + u.host + (u.port != (u.scheme == "https" ? 443 : 80) ? ":" + std::to_string(u.port) : "") + (loc[0] == '/' ? "" : "/") + loc;
        url = loc;
        if (r.status == 303 || ((r.status == 301 || r.status == 302) && method == "POST")) { method = "GET"; body.clear(); }
    }
    return makeResponse(I, r);
}
Value hGet(Interp& I, Value, Args& a) { return doRequest(I, "GET", a, 0); }
Value hPost(Interp& I, Value, Args& a) { return doRequest(I, "POST", a, 0); }
Value hPut(Interp& I, Value, Args& a) { return doRequest(I, "PUT", a, 0); }
Value hDelete(Interp& I, Value, Args& a) { return doRequest(I, "DELETE", a, 0); }
Value hHead(Interp& I, Value, Args& a) { return doRequest(I, "HEAD", a, 0); }
Value hPatch(Interp& I, Value, Args& a) { return doRequest(I, "PATCH", a, 0); }
Value hRequest(Interp& I, Value, Args& a) { if (a.pos.empty()) I.raise("TypeError", "request(metoda, url, ...)"); return doRequest(I, strOf(I, a.pos[0]), a, 1); }
Value hDownload(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "download");
    Args b;
    b.pos.push_back(a.pos[0]);
    b.kw = a.kw;
    Value r = doRequest(I, "GET", b, 0);
    Args none;
    respRaise(I, r, none);
    if (!writeAllFile(strOf(I, a.pos[1]), as<BytesObj>(F(r, "content"))->data)) I.raise("OSError", "download(): nie można zapisać pliku '" + strOf(I, a.pos[1]) + "'");
    return Value::integer((int64_t)as<BytesObj>(F(r, "content"))->data.size());
}
Value hQuote(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "quote");
    return mkStr(urlEncode(strOf(I, a.pos[0]), false, strOf(I, argOrKw(a, 1, "safe", mkStr("/")))));
}
Value hUnquote(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "unquote"); return mkStr(urlDecode(strOf(I, a.pos[0]), true)); }
Value hUrlencode(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "urlencode"); if (!isKind(a.pos[0], Kind::Dict)) I.raise("TypeError", "urlencode(): oczekiwano słownika"); return mkStr(encodeQuery(I, a.pos[0])); }
Value hParseQs(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "parse_qs"); return parseQuery(strOf(I, a.pos[0])); }

// ---------------------------------------------------------------- serwer HTTP
const char* reasonOf(int st) {
    switch (st) {
        case 200: return "OK"; case 201: return "Created"; case 204: return "No Content"; case 301: return "Moved Permanently";
        case 302: return "Found"; case 304: return "Not Modified"; case 400: return "Bad Request"; case 401: return "Unauthorized";
        case 403: return "Forbidden"; case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 500: return "Internal Server Error";
        default: return st < 300 ? "OK" : st < 400 ? "Redirect" : st < 500 ? "Client Error" : "Server Error";
    }
}
// wynik funkcji obsługi -> (status, nagłówki, treść):
//   tekst / bytes | słownik lub lista (JSON) | (status, treść) | (status, nagłówki, treść) | none (204)
void buildReply(Interp& I, const Value& res, int& status, std::vector<std::pair<std::string, std::string>>& headers, std::string& body) {
    status = 200;
    Value content = res;
    if (isKind(res, Kind::Tuple)) {
        auto& it = as<TupleObj>(res)->items;
        if (it.size() == 2) { status = (int)it[0].i; content = it[1]; }
        else if (it.size() == 3) {
            status = (int)it[0].i;
            content = it[2];
            if (isKind(it[1], Kind::Dict)) as<DictObj>(it[1])->each([&](const Value& k, const Value& v) { headers.push_back({strOf(I, k), strOf(I, v)}); });
        } else I.raise("TypeError", "funkcja obsługi HTTP: krotka musi mieć postać (status, treść) albo (status, nagłówki, treść)");
    }
    auto has = [&](const char* n) { for (auto& h : headers) if (strLower(h.first) == n) return true; return false; };
    std::string type;
    if (content.isNone()) { if (!isKind(res, Kind::Tuple)) status = 204; }
    else if (isKind(content, Kind::Bytes)) { body = as<BytesObj>(content)->data; type = "application/octet-stream"; }
    else if (isKind(content, Kind::Dict) || isKind(content, Kind::List)) { body = jsonDumps(I, content); type = "application/json; charset=utf-8"; }
    else {
        body = strOf(I, content);
        size_t st = body.find_first_not_of(" \t\r\n");
        type = st != std::string::npos && body[st] == '<' ? "text/html; charset=utf-8" : "text/plain; charset=utf-8";
    }
    if (!type.empty() && !has("content-type")) headers.push_back({"Content-Type", type});
}
bool serveOne(Interp& I, sock_t c, const Value& handler, const std::string& peer) {
    std::string data;
    char buf[16384];
    size_t he = std::string::npos, need = 0;
    for (;;) {
        waitSock(I, c, false, 30, "serwer HTTP");
        int n = (int)::recv(c, buf, sizeof buf, 0);
        if (n <= 0) break;
        data.append(buf, (size_t)n);
        if (he == std::string::npos) {
            he = data.find("\r\n\r\n");
            if (he != std::string::npos) {
                HttpResult tmp;
                parseHead(data.substr(0, he), tmp);
                need = (size_t)std::strtoull(headerOf(tmp, "content-length").c_str(), nullptr, 10);
            } else if (data.size() > (1u << 20)) return false;
        }
        if (he != std::string::npos && data.size() >= he + 4 + need) break;
    }
    if (he == std::string::npos) return false;
    std::string head = data.substr(0, he);
    size_t eol = head.find("\r\n");
    std::string line = head.substr(0, eol);
    size_t s1 = line.find(' '), s2 = line.rfind(' ');
    if (s1 == std::string::npos || s2 <= s1) return false;
    HttpResult hdrs;
    parseHead(head, hdrs);
    Value req = newInst(I, g_reqCls);
    std::string target = line.substr(s1 + 1, s2 - s1 - 1), query;
    size_t q = target.find('?');
    if (q != std::string::npos) { query = target.substr(q + 1); target.resize(q); }
    F(req, "method") = mkStr(line.substr(0, s1));
    F(req, "path") = mkStr(urlDecode(target, false));
    F(req, "query") = parseQuery(query);
    Value h = mkDict();
    for (auto& kv : hdrs.headers) as<DictObj>(h)->set(mkStr(strLower(kv.first)), mkStr(kv.second));
    F(req, "headers") = h;
    std::string body = data.substr(he + 4, need);
    F(req, "body") = mkBytes(body);
    F(req, "text") = mkStr(body);
    F(req, "client") = mkStr(peer);
    int status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string out;
    try {
        Value res = I.call1(handler, req);
        buildReply(I, res, status, headers, out);
    } catch (AxThrow& e) {
        status = 500;
        headers.clear();
        headers.push_back({"Content-Type", "text/plain; charset=utf-8"});
        out = "500 Internal Server Error\n";
        std::fflush(stdout);
        std::fprintf(stderr, "%s\n%s\n", L("Błąd w funkcji obsługi żądania HTTP:", "Error in HTTP request handler:"), I.formatException(e.exc).c_str());
    }
    std::string reply = "HTTP/1.1 " + std::to_string(status) + " " + reasonOf(status) + "\r\n";
    for (auto& kv : headers) reply += kv.first + ": " + kv.second + "\r\n";
    reply += "Content-Length: " + std::to_string(out.size()) + "\r\nConnection: close\r\n\r\n";
    if (as<StrObj>(F(req, "method"))->s != "HEAD") reply += out;
    size_t sent = 0;
    while (sent < reply.size()) {
        waitSock(I, c, true, 30, "serwer HTTP");
        int n = (int)::send(c, reply.data() + sent, (int)(reply.size() - sent), 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
    return true;
}
Value reqJson(Interp& I, Value self, Args&) { return jsonLoads(I, as<StrObj>(F(self, "text"))->s); }
Value reqForm(Interp&, Value self, Args&) { return parseQuery(as<StrObj>(F(self, "text"))->s); }
Value reqRepr(Interp&, Value self, Args&) { return mkStr("<Request " + as<StrObj>(F(self, "method"))->s + " " + as<StrObj>(F(self, "path"))->s + ">"); }
// serve(port, funkcja, host = "127.0.0.1", max_requests = none, ready = none)
// Każde żądanie obsługuje osobne zadanie; ready (Event albo funkcja) jest ustawiane, gdy serwer nasłuchuje.
Value hServe(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "serve");
    netInit();
    int64_t port = argInt(I, a, 0, "serve");
    Value handler = a.pos[1];
    std::string host = strOf(I, kw(a, "host", mkStr("127.0.0.1")));
    Value maxV = kw(a, "max_requests"), ready = kw(a, "ready");
    int64_t maxReq = maxV.isNone() ? -1 : maxV.i;
    sockaddr_in sa;
    resolve(I, mkTuple({mkStr(host), Value::integer(port)}), sa, "serve()");
    sock_t ls = ::socket(AF_INET, SOCK_STREAM, 0);
    if (ls == AX_BADSOCK) I.raise("OSError", "serve(): " + sockError());
    int yes = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof yes);
    if (::bind(ls, (sockaddr*)&sa, sizeof sa) != 0 || ::listen(ls, 64) != 0) { std::string e = sockError(); closeSock(ls); I.raise("OSError", "serve(): nie można nasłuchiwać na porcie " + std::to_string(port) + ": " + e); }
    if (!ready.isNone()) {
        static int setId = intern("set");
        Value m;
        if (I.tryGetAttr(ready, setId, m)) { Args none; I.call(m, none); } else I.call0(ready);
    }
    auto active = std::make_shared<int64_t>(0);
    int64_t served = 0;
    try {
        while (maxReq < 0 || served < maxReq) {
            waitSock(I, ls, false, -1, "serve()");
            sockaddr_in ca;
            socklen_t len = sizeof ca;
            sock_t c = ::accept(ls, (sockaddr*)&ca, &len);
            if (c == AX_BADSOCK) continue;
            served++;
            std::string peer = strOf(I, as<TupleObj>(addrTuple(ca))->items[0]);
            Interp* ip = &I;
            (*active)++;
            schedSpawn(I, [ip, c, handler, peer, active]() -> Value {
                try { serveOne(*ip, c, handler, peer); } catch (...) { closeSock(c); (*active)--; throw; }
                closeSock(c);
                (*active)--;
                return Value();
            }, "http");
        }
        schedWait(I, [active] { return *active == 0; }, 0);
    } catch (...) { closeSock(ls); throw; }
    closeSock(ls);
    return Value::integer(served);
}

} // namespace

Value netModule(Interp& I, const std::string& name) {
    if (name == "socket") {
        netInit();
        if (!g_sockCls)
            g_sockCls = nativeClass(I, "socket", sockCtor, {{"connect", sockConnect}, {"bind", sockBind}, {"listen", sockListen}, {"accept", sockAccept},
                                                            {"send", sockSend}, {"sendall", sockSend}, {"recv", sockRecv}, {"sendto", sockSendto},
                                                            {"recvfrom", sockRecvfrom}, {"close", sockClose}, {"settimeout", sockSettimeout},
                                                            {"getsockname", sockGetsockname}, {"__enter__", sockEnter}, {"__exit__", sockExit}});
        return module("socket", {{"socket", classVal(I, g_sockCls)}, {"AF_INET", Value::integer(AF_INET)}, {"SOCK_STREAM", Value::integer(SOCK_STREAM)},
                                 {"SOCK_DGRAM", Value::integer(SOCK_DGRAM)}, {"create_connection", fn("create_connection", sockCreateConnection)},
                                 {"gethostbyname", fn("gethostbyname", sockGethostbyname)}, {"gethostname", fn("gethostname", sockGethostname)}});
    }
    if (name == "http" || name == "requests" || name == "urllib") {
        if (!g_respCls) {
            g_respCls = nativeClass(I, "Response", nullptr, {{"json", respJson}, {"raise_for_status", respRaise}, {"__repr__", respRepr}});
            g_reqCls = nativeClass(I, "Request", nullptr, {{"json", reqJson}, {"form", reqForm}, {"__repr__", reqRepr}});
        }
        return module("http", {{"get", fn("get", hGet)}, {"post", fn("post", hPost)}, {"put", fn("put", hPut)}, {"delete", fn("delete", hDelete)},
                               {"head", fn("head", hHead)}, {"patch", fn("patch", hPatch)}, {"request", fn("request", hRequest)},
                               {"download", fn("download", hDownload)}, {"serve", fn("serve", hServe)}, {"quote", fn("quote", hQuote)},
                               {"unquote", fn("unquote", hUnquote)}, {"urlencode", fn("urlencode", hUrlencode)}, {"parse_qs", fn("parse_qs", hParseQs)}});
    }
    return Value();
}

} // namespace ax
