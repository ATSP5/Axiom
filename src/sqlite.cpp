// Axiom — moduł sqlite3 (alias sqlite): baza SQLite jak sqlite3 w Pythonie.
// Biblioteka SQLite jest ładowana z systemu przy pierwszym imporcie, bez dołączania jej do Axiom:
// Windows: sqlite3.dll (z katalogu programu), a gdy jej brak — systemowa winsqlite3.dll (Windows 10+);
// Linux: libsqlite3.so.0; macOS: libsqlite3.dylib.
//
//   import sqlite3;
//   db = sqlite3.connect("dane.db");          # albo ":memory:"
//   db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, nazwa TEXT)");
//   db.execute("INSERT INTO t (nazwa) VALUES (?)", ["Ala"]);
//   db.commit();
//   for wiersz in db.execute("SELECT * FROM t WHERE id > :od", {"od": 0}) { print(wiersz); }
//
// Transakcje jak w Pythonie: INSERT / UPDATE / DELETE / REPLACE otwierają transakcję (BEGIN), którą
// zatwierdza commit(); close() bez commit() ją wycofuje. isolation_level = none: tryb autocommit.
#include "native.h"
#include <cctype>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ax {

using namespace nat;

namespace {

// ---------------------------------------------------------------- funkcje biblioteki SQLite
struct sqlite3;
struct sqlite3_stmt;
using Dtor = void (*)(void*);
const Dtor kTransient = (Dtor)(intptr_t)-1;   // SQLITE_TRANSIENT: SQLite kopiuje dane
enum { SQ_OK = 0, SQ_ROW = 100, SQ_DONE = 101, SQ_INTEGER = 1, SQ_FLOAT = 2, SQ_TEXT = 3, SQ_BLOB = 4, SQ_NULL = 5 };

struct Api {
    bool loaded = false;
    std::string from;
    int (*open)(const char*, sqlite3**);
    int (*close_v2)(sqlite3*);
    const char* (*errmsg)(sqlite3*);
    int (*extended_errcode)(sqlite3*);
    int (*prepare_v2)(sqlite3*, const char*, int, sqlite3_stmt**, const char**);
    int (*step)(sqlite3_stmt*);
    int (*finalize)(sqlite3_stmt*);
    int (*bind_parameter_count)(sqlite3_stmt*);
    const char* (*bind_parameter_name)(sqlite3_stmt*, int);
    int (*bind_null)(sqlite3_stmt*, int);
    int (*bind_int64)(sqlite3_stmt*, int, long long);
    int (*bind_double)(sqlite3_stmt*, int, double);
    int (*bind_text)(sqlite3_stmt*, int, const char*, int, Dtor);
    int (*bind_blob)(sqlite3_stmt*, int, const void*, int, Dtor);
    int (*column_count)(sqlite3_stmt*);
    const char* (*column_name)(sqlite3_stmt*, int);
    int (*column_type)(sqlite3_stmt*, int);
    long long (*column_int64)(sqlite3_stmt*, int);
    double (*column_double)(sqlite3_stmt*, int);
    const unsigned char* (*column_text)(sqlite3_stmt*, int);
    const void* (*column_blob)(sqlite3_stmt*, int);
    int (*column_bytes)(sqlite3_stmt*, int);
    int (*changes)(sqlite3*);
    long long (*last_insert_rowid)(sqlite3*);
    int (*get_autocommit)(sqlite3*);
    int (*busy_timeout)(sqlite3*, int);
    const char* (*libversion)();
    int (*stmt_readonly)(sqlite3_stmt*);
} g_api;

void* openLib(const char* name) {
#ifdef _WIN32
    // sqlite3.dll tylko z katalogu programu, winsqlite3.dll tylko z System32: nie z PATH ani katalogu
    // roboczego, gdzie bywają niezgodne kopie (np. z innych narzędzi) albo podstawione biblioteki
    DWORD flags = std::strcmp(name, "winsqlite3.dll") == 0 ? LOAD_LIBRARY_SEARCH_SYSTEM32 : LOAD_LIBRARY_SEARCH_APPLICATION_DIR;
    return (void*)LoadLibraryExA(name, nullptr, flags);
#else
    return dlopen(name, RTLD_NOW);
#endif
}
void* sym(void* lib, const char* name) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

void loadApi(Interp& I) {
    if (g_api.loaded) return;
#ifdef _WIN32
    const char* names[] = {"sqlite3.dll", "winsqlite3.dll"};
#elif defined(__APPLE__)
    const char* names[] = {"libsqlite3.dylib", "/usr/lib/libsqlite3.dylib"};
#else
    const char* names[] = {"libsqlite3.so.0", "libsqlite3.so"};
#endif
    void* lib = nullptr;
    for (const char* n : names) if ((lib = openLib(n))) { g_api.from = n; break; }
    if (!lib) I.raise("ImportError", "sqlite3: nie znaleziono biblioteki SQLite (Windows: sqlite3.dll / winsqlite3.dll, Linux: libsqlite3.so.0 — pakiet libsqlite3-0)");
    bool ok = true;
    auto get = [&](auto& f, const char* n) {
        f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(sym(lib, n));
        if (!f) ok = false;
    };
    get(g_api.open, "sqlite3_open");
    get(g_api.close_v2, "sqlite3_close_v2");
    get(g_api.errmsg, "sqlite3_errmsg");
    get(g_api.extended_errcode, "sqlite3_extended_errcode");
    get(g_api.prepare_v2, "sqlite3_prepare_v2");
    get(g_api.step, "sqlite3_step");
    get(g_api.finalize, "sqlite3_finalize");
    get(g_api.bind_parameter_count, "sqlite3_bind_parameter_count");
    get(g_api.bind_parameter_name, "sqlite3_bind_parameter_name");
    get(g_api.bind_null, "sqlite3_bind_null");
    get(g_api.bind_int64, "sqlite3_bind_int64");
    get(g_api.bind_double, "sqlite3_bind_double");
    get(g_api.bind_text, "sqlite3_bind_text");
    get(g_api.bind_blob, "sqlite3_bind_blob");
    get(g_api.column_count, "sqlite3_column_count");
    get(g_api.column_name, "sqlite3_column_name");
    get(g_api.column_type, "sqlite3_column_type");
    get(g_api.column_int64, "sqlite3_column_int64");
    get(g_api.column_double, "sqlite3_column_double");
    get(g_api.column_text, "sqlite3_column_text");
    get(g_api.column_blob, "sqlite3_column_blob");
    get(g_api.column_bytes, "sqlite3_column_bytes");
    get(g_api.changes, "sqlite3_changes");
    get(g_api.last_insert_rowid, "sqlite3_last_insert_rowid");
    get(g_api.get_autocommit, "sqlite3_get_autocommit");
    get(g_api.busy_timeout, "sqlite3_busy_timeout");
    get(g_api.libversion, "sqlite3_libversion");
    get(g_api.stmt_readonly, "sqlite3_stmt_readonly");
    if (!ok) I.raise("ImportError", "sqlite3: biblioteka " + g_api.from + " nie ma wymaganych funkcji (zbyt stara wersja SQLite)");
    // wymagane, gdy biblioteka jest zbudowana z SQLITE_OMIT_AUTOINIT; w pozostałych nieszkodliwe
    if (auto init = reinterpret_cast<int (*)()>(sym(lib, "sqlite3_initialize")))
        if (init() != SQ_OK) I.raise("ImportError", "sqlite3: nie udało się zainicjować biblioteki " + g_api.from);
    g_api.loaded = true;
}

// ---------------------------------------------------------------- wyjątki (jak w Pythonie)
// Error <- Exception; OperationalError, IntegrityError, ProgrammingError <- Error
ClassObj* g_connCls = nullptr;
ClassObj* g_curCls = nullptr;
std::vector<std::pair<const char*, ClassObj*>> g_errors;

void makeErrors(Interp& I) {
    if (!g_errors.empty()) return;
    auto add = [&](const char* name, const char* key, const char* base) {
        ClassObj* c = nativeClass(I, key, nullptr, {}, base);   // nazwa jak w Pythonie: sqlite3.OperationalError
        I.classes[key] = c;   // I.raise("sqlite3.X", ...)
        g_errors.push_back({name, c});
    };
    add("Error", "sqlite3.Error", "Exception");
    add("OperationalError", "sqlite3.OperationalError", "sqlite3.Error");
    add("IntegrityError", "sqlite3.IntegrityError", "sqlite3.Error");
    add("ProgrammingError", "sqlite3.ProgrammingError", "sqlite3.Error");
}

// błąd SQLite -> wyjątek; kody podstawowe: 19 CONSTRAINT -> IntegrityError, 21 MISUSE / 25 RANGE -> ProgrammingError
[[noreturn]] void sqlError(Interp& I, sqlite3* db, const std::string& ctx) {
    int code = db ? (g_api.extended_errcode(db) & 0xff) : 1;
    std::string msg = db ? g_api.errmsg(db) : "błąd SQLite";
    const char* cls = code == 19 ? "sqlite3.IntegrityError" : (code == 21 || code == 25) ? "sqlite3.ProgrammingError" : "sqlite3.OperationalError";
    I.raise(cls, ctx.empty() ? msg : ctx + ": " + msg);
}

sqlite3* dbOf(Interp& I, const Value& conn) {
    Value& h = F(conn, "__uchwyt__");
    if (!h.isInt() || h.i == 0) I.raise("sqlite3.ProgrammingError", "operacja na zamkniętej bazie danych");
    return (sqlite3*)(intptr_t)h.i;
}

// ---------------------------------------------------------------- parametry i wiersze
void bindOne(Interp& I, sqlite3_stmt* st, int idx, const Value& v) {
    int rc;
    if (v.isNone()) rc = g_api.bind_null(st, idx);
    else if (v.isBool()) rc = g_api.bind_int64(st, idx, v.b ? 1 : 0);
    else if (v.isInt()) rc = g_api.bind_int64(st, idx, v.i);
    else if (v.isFloat()) rc = g_api.bind_double(st, idx, v.f);
    else if (isKind(v, Kind::Str)) { auto& s = as<StrObj>(v)->s; rc = g_api.bind_text(st, idx, s.data(), (int)s.size(), kTransient); }
    else if (isKind(v, Kind::Bytes)) { auto& s = as<BytesObj>(v)->data; rc = g_api.bind_blob(st, idx, s.data(), (int)s.size(), kTransient); }
    else I.raise("sqlite3.ProgrammingError", "parametr " + std::to_string(idx) + ": nieobsługiwany typ '" + I.typeName(v) +
                                              "' (dozwolone: none, bool, int, float, str, bytes)");
    if (rc != SQ_OK) I.raise("sqlite3.ProgrammingError", "nie można przypisać parametru " + std::to_string(idx));
}
void bindParams(Interp& I, sqlite3_stmt* st, const Value& params) {
    int n = g_api.bind_parameter_count(st);
    if (params.isNone()) {
        if (n) I.raise("sqlite3.ProgrammingError", "zapytanie ma " + std::to_string(n) + " parametrów, nie podano żadnego");
        return;
    }
    if (isKind(params, Kind::Dict)) {   // :nazwa / @nazwa / $nazwa
        auto* d = as<DictObj>(params);
        for (int i = 1; i <= n; i++) {
            const char* nm = g_api.bind_parameter_name(st, i);
            if (!nm || !*nm || *nm == '?') I.raise("sqlite3.ProgrammingError", "słownik parametrów wymaga nazwanych parametrów (:nazwa), a zapytanie ma '?'");
            Value* v = d->find(mkStr(nm + 1));
            if (!v) I.raise("sqlite3.ProgrammingError", std::string("brak wartości parametru '") + (nm + 1) + "'");
            bindOne(I, st, i, *v);
        }
        return;
    }
    if (!isKind(params, Kind::List) && !isKind(params, Kind::Tuple))
        I.raise("sqlite3.ProgrammingError", "parametry: oczekiwano listy, krotki albo słownika, nie '" + I.typeName(params) + "'");
    auto items = I.toVector(params);
    if ((int)items.size() != n)
        I.raise("sqlite3.ProgrammingError", "zapytanie ma " + std::to_string(n) + " parametrów, podano " + std::to_string(items.size()));
    for (int i = 1; i <= n; i++) bindOne(I, st, i, items[(size_t)i - 1]);
}
Value rowOf(sqlite3_stmt* st) {
    int n = g_api.column_count(st);
    std::vector<Value> row;
    row.reserve((size_t)n);
    for (int i = 0; i < n; i++) {
        switch (g_api.column_type(st, i)) {
            case SQ_INTEGER: row.push_back(Value::integer(g_api.column_int64(st, i))); break;
            case SQ_FLOAT: row.push_back(Value::flt(g_api.column_double(st, i))); break;
            case SQ_TEXT: {
                const char* t = (const char*)g_api.column_text(st, i);
                row.push_back(mkStr(std::string(t ? t : "", (size_t)g_api.column_bytes(st, i))));
                break;
            }
            case SQ_BLOB: {
                const char* b = (const char*)g_api.column_blob(st, i);
                int len = g_api.column_bytes(st, i);
                row.push_back(mkBytes(std::string(b ? b : "", b ? (size_t)len : 0)));
                break;
            }
            default: row.push_back(Value());
        }
    }
    return mkTuple(row);
}

// ---------------------------------------------------------------- kursor
// pola: __conn__ (połączenie), __stmt__ (int: aktywne zapytanie z gotowym wierszem albo 0),
// rowcount, lastrowid, description
void curFinish(const Value& cur) {
    Value& s = F(cur, "__stmt__");
    if (s.isInt() && s.i) g_api.finalize((sqlite3_stmt*)(intptr_t)s.i);
    s = Value::integer(0);
}
bool isDml(const std::string& sql) {
    size_t p = 0;
    while (p < sql.size()) {   // pomija odstępy i komentarze -- na początku
        if (std::isspace((unsigned char)sql[p])) { p++; continue; }
        if (sql.compare(p, 2, "--") == 0) { while (p < sql.size() && sql[p] != '\n') p++; continue; }
        break;
    }
    std::string w;
    while (p < sql.size() && std::isalpha((unsigned char)sql[p])) w += (char)std::toupper((unsigned char)sql[p++]);
    return w == "INSERT" || w == "UPDATE" || w == "DELETE" || w == "REPLACE";
}
void execSimple(Interp& I, sqlite3* db, const char* sql) {
    sqlite3_stmt* st = nullptr;
    if (g_api.prepare_v2(db, sql, -1, &st, nullptr) != SQ_OK) sqlError(I, db, sql);
    int rc = g_api.step(st);
    g_api.finalize(st);
    if (rc != SQ_DONE && rc != SQ_ROW) sqlError(I, db, sql);
}

Value curExecute(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 2, "execute");
    Value conn = F(self, "__conn__");
    sqlite3* db = dbOf(I, conn);
    curFinish(self);
    std::string sql = argStr(I, a, 0, "execute");
    sqlite3_stmt* st = nullptr;
    const char* tail = nullptr;
    if (g_api.prepare_v2(db, sql.c_str(), (int)sql.size(), &st, &tail) != SQ_OK) sqlError(I, db, "");
    if (!st) { F(self, "rowcount") = Value::integer(-1); F(self, "description") = Value(); return self; }   // pusty tekst / sam komentarz
    for (const char* p = tail; p && *p; p++)
        if (!std::isspace((unsigned char)*p) && *p != ';') {
            g_api.finalize(st);
            I.raise("sqlite3.ProgrammingError", "execute() wykonuje jedno zapytanie — kilka naraz: executescript()");
        }
    try { bindParams(I, st, a.pos.size() > 1 ? a.pos[1] : Value()); } catch (...) { g_api.finalize(st); throw; }
    // transakcja jak w Pythonie: przed zmianą danych BEGIN (chyba że isolation_level = none)
    if (isDml(sql) && g_api.get_autocommit(db) && !F(conn, "__autocommit__").isBool()) {
        try { execSimple(I, db, "BEGIN"); } catch (...) { g_api.finalize(st); throw; }
    }
    int rc = g_api.step(st);
    int ncol = g_api.column_count(st);
    if (ncol > 0) {
        std::vector<Value> desc;
        for (int i = 0; i < ncol; i++) {
            const char* nm = g_api.column_name(st, i);
            desc.push_back(mkTuple({mkStr(nm ? nm : ""), Value(), Value(), Value(), Value(), Value(), Value()}));
        }
        F(self, "description") = mkTuple(desc);
    } else F(self, "description") = Value();
    if (rc == SQ_ROW) {
        F(self, "__stmt__") = Value::integer((int64_t)(intptr_t)st);
        F(self, "rowcount") = Value::integer(-1);
        return self;
    }
    if (rc != SQ_DONE) { g_api.finalize(st); sqlError(I, db, ""); }
    bool readonly = g_api.stmt_readonly(st) != 0;
    g_api.finalize(st);
    F(self, "rowcount") = Value::integer(readonly ? -1 : g_api.changes(db));
    if (!readonly) F(self, "lastrowid") = Value::integer(g_api.last_insert_rowid(db));
    return self;
}
// następny wiersz albo none
Value curNext(Interp& I, const Value& self) {
    Value& s = F(self, "__stmt__");
    if (!s.isInt() || s.i == 0) return Value();
    auto* st = (sqlite3_stmt*)(intptr_t)s.i;
    Value row = rowOf(st);
    int rc = g_api.step(st);
    if (rc != SQ_ROW) {
        sqlite3* db = dbOf(I, F(self, "__conn__"));
        curFinish(self);
        if (rc != SQ_DONE) sqlError(I, db, "");
    }
    return row;
}
Value curFetchone(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "fetchone"); return curNext(I, self); }
Value curFetchall(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "fetchall");
    std::vector<Value> rows;
    for (Value r = curNext(I, self); !r.isNone(); r = curNext(I, self)) rows.push_back(r);
    return mkList(rows);
}
Value curFetchmany(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 1, "fetchmany");
    int64_t n = a.pos.empty() ? 1 : argInt(I, a, 0, "fetchmany");
    std::vector<Value> rows;
    for (int64_t k = 0; k < n; k++) {
        Value r = curNext(I, self);
        if (r.isNone()) break;
        rows.push_back(r);
    }
    return mkList(rows);
}
Value curExecutemany(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "executemany");
    int64_t total = 0;
    I.iterate(a.pos[1], [&](const Value& params) {
        Args b;
        b.pos = {a.pos[0], params};
        curExecute(I, self, b);
        curFinish(self);
        Value rc = F(self, "rowcount");
        if (rc.isInt() && rc.i > 0) total += rc.i;
        return true;
    });
    F(self, "rowcount") = Value::integer(total);
    return self;
}
Value curClose(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "close"); curFinish(self); return Value(); }
Value curIter(Interp& I, Value self, Args& a) { return curFetchall(I, self, a); }   // for wiersz in kursor { ... }
Value curRepr(Interp&, Value, Args&) { return mkStr("<sqlite3.Cursor>"); }

Value newCursor(Interp& I, const Value& conn) {
    Value c = newInst(I, g_curCls);
    F(c, "__conn__") = conn;
    F(c, "__stmt__") = Value::integer(0);
    F(c, "rowcount") = Value::integer(-1);
    F(c, "lastrowid") = Value();
    F(c, "description") = Value();
    F(c, "connection") = conn;
    return c;
}

// ---------------------------------------------------------------- połączenie
Value sqConnect(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "connect");
    loadApi(I);
    std::string path = isKind(a.pos[0], Kind::Str) ? as<StrObj>(a.pos[0])->s : I.str(a.pos[0]);   // także Path
    sqlite3* db = nullptr;
    if (g_api.open(path.c_str(), &db) != SQ_OK) {
        std::string m = db ? g_api.errmsg(db) : "brak pamięci";
        if (db) g_api.close_v2(db);
        I.raise("sqlite3.OperationalError", "connect('" + path + "'): " + m);
    }
    Value timeout = kw(a, "timeout");
    g_api.busy_timeout(db, (int)((timeout.isNum() ? timeout.num() : 5.0) * 1000));
    Value c = newInst(I, g_connCls);
    F(c, "__uchwyt__") = Value::integer((int64_t)(intptr_t)db);
    // isolation_level = none: autocommit (bez niejawnego BEGIN)
    if (const Value* iso = a.getKw(intern("isolation_level")); iso && iso->isNone()) F(c, "__autocommit__") = Value::boolean(true);
    F(c, "path") = mkStr(path);
    return c;
}
Value connCursor(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "cursor"); dbOf(I, self); return newCursor(I, self); }
Value connExecute(Interp& I, Value self, Args& a) { Value c = newCursor(I, self); return curExecute(I, c, a); }
Value connExecutemany(Interp& I, Value self, Args& a) { Value c = newCursor(I, self); return curExecutemany(I, c, a); }
Value connExecutescript(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "executescript");
    sqlite3* db = dbOf(I, self);
    if (!g_api.get_autocommit(db)) execSimple(I, db, "COMMIT");   // jak w Pythonie: najpierw zatwierdza
    std::string sql = argStr(I, a, 0, "executescript");
    const char* p = sql.c_str();
    while (p && *p) {
        sqlite3_stmt* st = nullptr;
        const char* tail = nullptr;
        if (g_api.prepare_v2(db, p, -1, &st, &tail) != SQ_OK) sqlError(I, db, "executescript");
        if (st) {
            int rc;
            while ((rc = g_api.step(st)) == SQ_ROW) {}
            g_api.finalize(st);
            if (rc != SQ_DONE) sqlError(I, db, "executescript");
        }
        p = tail;
    }
    return newCursor(I, self);
}
Value connCommit(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "commit");
    sqlite3* db = dbOf(I, self);
    if (!g_api.get_autocommit(db)) execSimple(I, db, "COMMIT");
    return Value();
}
Value connRollback(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "rollback");
    sqlite3* db = dbOf(I, self);
    if (!g_api.get_autocommit(db)) execSimple(I, db, "ROLLBACK");
    return Value();
}
Value connClose(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "close");
    Value& h = F(self, "__uchwyt__");
    if (h.isInt() && h.i) {
        auto* db = (sqlite3*)(intptr_t)h.i;
        if (!g_api.get_autocommit(db)) { try { execSimple(I, db, "ROLLBACK"); } catch (...) {} }   // niezatwierdzone zmiany przepadają
        g_api.close_v2(db);   // v2: niedokończone kursory nie blokują zamknięcia
    }
    h = Value::integer(0);
    return Value();
}
Value connChanges(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "total_changes"); return Value::integer(g_api.changes(dbOf(I, self))); }
Value connInTx(Interp& I, Value self, Args& a) { argCount(I, a, 0, 0, "in_transaction"); return Value::boolean(!g_api.get_autocommit(dbOf(I, self))); }
Value connEnter(Interp&, Value self, Args&) { return self; }
// with db { ... }: zatwierdza przy powodzeniu, wycofuje przy wyjątku (nie zamyka — jak w Pythonie)
Value connExit(Interp& I, Value self, Args& a) {
    Args none;
    bool failed = !a.pos.empty() && !a.pos[0].isNone();
    if (failed) connRollback(I, self, none);
    else connCommit(I, self, none);
    return Value::boolean(false);
}
Value connRepr(Interp& I, Value self, Args&) {
    Value& h = F(self, "__uchwyt__");
    return mkStr("<sqlite3.Connection '" + I.str(F(self, "path")) + "'" + (h.isInt() && h.i ? "" : " (zamknięte)") + ">");
}

} // namespace

Value sqliteModule(Interp& I, const std::string& name) {
    if (name != "sqlite3" && name != "sqlite") return Value();
    loadApi(I);
    makeErrors(I);
    if (!g_connCls) {
        g_connCls = nativeClass(I, "Connection", nullptr,
                                {{"cursor", connCursor}, {"execute", connExecute}, {"executemany", connExecutemany},
                                 {"executescript", connExecutescript}, {"commit", connCommit}, {"rollback", connRollback},
                                 {"close", connClose}, {"total_changes", connChanges}, {"in_transaction", connInTx},
                                 {"__enter__", connEnter}, {"__exit__", connExit}, {"__repr__", connRepr}});
        g_curCls = nativeClass(I, "Cursor", nullptr,
                               {{"execute", curExecute}, {"executemany", curExecutemany}, {"fetchone", curFetchone},
                                {"fetchall", curFetchall}, {"fetchmany", curFetchmany}, {"close", curClose},
                                {"__iter__", curIter}, {"__repr__", curRepr}});
    }
    std::vector<std::pair<const char*, Value>> items = {
        {"connect", fn("connect", sqConnect)},
        {"sqlite_version", mkStr(g_api.libversion())},
        {"library", mkStr(g_api.from)},
        {"Connection", classVal(I, g_connCls)},
        {"Cursor", classVal(I, g_curCls)},
    };
    for (auto& e : g_errors) items.push_back({e.first, classVal(I, e.second)});
    return module("sqlite3", items);
}

} // namespace ax
