// Axiom — most do Pythona (etap 6): import py "numpy" as np.
//
// Biblioteka Pythona (python3XY.dll / libpython3.X.so) jest ładowana dynamicznie przy pierwszym imporcie,
// więc interpreter nie zależy od Pythona. Używamy wyłącznie stabilnego C API (bez makr i struktur), dlatego
// działa każda wersja 3.8+. Wybór biblioteki: AXIOM_PYTHON (plik biblioteki albo katalog instalacji),
// potem python3*.dll na PATH i w typowych katalogach instalacji (Windows), libpython3.*.so (Linux).
//
// Konwersja wartości: none, bool, int, float, str, bytes, listy, krotki i słowniki są kopiowane
// (rekurencyjnie) w obie strony; macierze i tensory trafiają do Pythona jako listy (list[list[float]]).
// Każdy inny obiekt Pythona jest opakowywany w PyObject: atrybuty, wywołania (także z argumentami
// nazwanymi), indeksowanie, iteracja, len(), operatory arytmetyczne i porównania działają przez Pythona.
// Wyjątki Pythona stają się wyjątkami Axiom (ValueError, TypeError, KeyError... albo RuntimeError).
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "native.h"
#include <algorithm>
#include <cstring>
#include <filesystem>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ax {

using namespace nat;
namespace fs = std::filesystem;

bool gpuIsTensor(const Value& v);

namespace {

using PyObj = void;
using Py_ssize_t = std::intptr_t;

struct PyApi {
    bool tried = false, ok = false;
    std::string why, lib, version;
    void (*InitializeEx)(int) = nullptr;
    int (*IsInitialized)() = nullptr;
    PyObj* (*ImportModule)(const char*) = nullptr;
    PyObj* (*GetAttrString)(PyObj*, const char*) = nullptr;
    int (*SetAttrString)(PyObj*, const char*, PyObj*) = nullptr;
    int (*HasAttrString)(PyObj*, const char*) = nullptr;
    PyObj* (*Call)(PyObj*, PyObj*, PyObj*) = nullptr;
    int (*CallableCheck)(PyObj*) = nullptr;
    PyObj* (*TupleNew)(Py_ssize_t) = nullptr;
    int (*TupleSetItem)(PyObj*, Py_ssize_t, PyObj*) = nullptr;
    Py_ssize_t (*TupleSize)(PyObj*) = nullptr;
    PyObj* (*TupleGetItem)(PyObj*, Py_ssize_t) = nullptr;
    PyObj* (*ListNew)(Py_ssize_t) = nullptr;
    int (*ListSetItem)(PyObj*, Py_ssize_t, PyObj*) = nullptr;
    Py_ssize_t (*ListSize)(PyObj*) = nullptr;
    PyObj* (*ListGetItem)(PyObj*, Py_ssize_t) = nullptr;
    PyObj* (*DictNew)() = nullptr;
    int (*DictSetItem)(PyObj*, PyObj*, PyObj*) = nullptr;
    int (*DictNext)(PyObj*, Py_ssize_t*, PyObj**, PyObj**) = nullptr;
    PyObj* (*LongFromLongLong)(long long) = nullptr;
    long long (*LongAsLongLongAndOverflow)(PyObj*, int*) = nullptr;
    PyObj* (*LongFromString)(const char*, char**, int) = nullptr;
    PyObj* (*FloatFromDouble)(double) = nullptr;
    double (*FloatAsDouble)(PyObj*) = nullptr;
    PyObj* (*UnicodeFromStringAndSize)(const char*, Py_ssize_t) = nullptr;
    const char* (*UnicodeAsUTF8AndSize)(PyObj*, Py_ssize_t*) = nullptr;
    PyObj* (*BytesFromStringAndSize)(const char*, Py_ssize_t) = nullptr;
    int (*BytesAsStringAndSize)(PyObj*, char**, Py_ssize_t*) = nullptr;
    PyObj* (*BoolFromLong)(long) = nullptr;
    void (*IncRef)(PyObj*) = nullptr;
    void (*DecRef)(PyObj*) = nullptr;
    PyObj* (*ErrOccurred)() = nullptr;
    void (*ErrFetch)(PyObj**, PyObj**, PyObj**) = nullptr;
    void (*ErrNormalize)(PyObj**, PyObj**, PyObj**) = nullptr;
    void (*ErrClear)() = nullptr;
    PyObj* (*ObjStr)(PyObj*) = nullptr;
    PyObj* (*ObjRepr)(PyObj*) = nullptr;
    int (*IsInstance)(PyObj*, PyObj*) = nullptr;
    PyObj* (*Type)(PyObj*) = nullptr;
    PyObj* (*GetItem)(PyObj*, PyObj*) = nullptr;
    int (*SetItem)(PyObj*, PyObj*, PyObj*) = nullptr;
    Py_ssize_t (*Size)(PyObj*) = nullptr;
    PyObj* (*GetIter)(PyObj*) = nullptr;
    PyObj* (*IterNext)(PyObj*) = nullptr;
    PyObj* (*RichCompare)(PyObj*, PyObj*, int) = nullptr;
    int (*IsTrue)(PyObj*) = nullptr;
    PyObj* (*NumAdd)(PyObj*, PyObj*) = nullptr;
    PyObj* (*NumSub)(PyObj*, PyObj*) = nullptr;
    PyObj* (*NumMul)(PyObj*, PyObj*) = nullptr;
    PyObj* (*NumDiv)(PyObj*, PyObj*) = nullptr;
    PyObj* (*NumFloorDiv)(PyObj*, PyObj*) = nullptr;
    PyObj* (*NumMod)(PyObj*, PyObj*) = nullptr;
    PyObj* (*NumPow)(PyObj*, PyObj*, PyObj*) = nullptr;
    PyObj* (*NumMatMul)(PyObj*, PyObj*) = nullptr;
    PyObj* (*NumNeg)(PyObj*) = nullptr;
    PyObj* (*AddModule)(const char*) = nullptr;
    PyObj* (*ModuleGetDict)(PyObj*) = nullptr;
    PyObj* (*RunString)(const char*, int, PyObj*, PyObj*) = nullptr;
    const char* (*GetVersion)() = nullptr;
    PyObj *None = nullptr, *TBool = nullptr, *TLong = nullptr, *TFloat = nullptr, *TStr = nullptr, *TBytes = nullptr,
          *TList = nullptr, *TTuple = nullptr, *TDict = nullptr;
};

PyApi g_py;

void* openLib(const std::string& path) {
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w((size_t)std::max(0, n - 1), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
    bool abs = path.find_first_of("\\/") != std::string::npos;
    return (void*)LoadLibraryExW(w.c_str(), nullptr, abs ? LOAD_WITH_ALTERED_SEARCH_PATH : 0);
#else
    return dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);   // GLOBAL: moduły rozszerzeń (numpy) widzą symbole Pythona
#endif
}
void* symOf(void* lib, const char* name) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

std::string u8(const fs::path& p) { auto s = p.u8string(); return std::string(s.begin(), s.end()); }

// pliki bibliotek Pythona w katalogu (najnowsza wersja pierwsza)
void libsIn(const fs::path& dir, std::vector<std::string>& out) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    std::vector<std::pair<int, std::string>> found;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        std::string n = u8(e.path().filename());
#ifdef _WIN32
        // python310.dll, python311.dll... (python3.dll to tylko przekierowanie)
        if (n.size() > 10 && n.rfind("python3", 0) == 0 && n.substr(n.size() - 4) == ".dll" && std::isdigit((unsigned char)n[7]))
            found.emplace_back(std::atoi(n.c_str() + 7), u8(e.path()));
#else
        if (n.rfind("libpython3.", 0) == 0 && n.find(".so") != std::string::npos)
            found.emplace_back(std::atoi(n.c_str() + 11), u8(e.path()));
#endif
    }
    std::sort(found.begin(), found.end(), [](auto& a, auto& b) { return a.first > b.first; });
    for (auto& f : found) out.push_back(f.second);
}

std::vector<std::string> pythonCandidates() {
    std::vector<std::string> c;
    if (const char* p = std::getenv("AXIOM_PYTHON")) {
        std::error_code ec;
        if (fs::is_directory(fs::u8path(p), ec)) { libsIn(fs::u8path(p), c); libsIn(fs::u8path(p) / "lib", c); }
        else c.push_back(p);
        return c;   // jawny wybór: nie szukamy dalej
    }
#ifdef _WIN32
    // katalogi z PATH (python.exe obok python3XY.dll)
    if (const char* path = std::getenv("PATH")) {
        std::string s = path;
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t e = s.find(';', pos);
            std::string d = s.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
            if (!d.empty() && d.find("WindowsApps") == std::string::npos) libsIn(fs::u8path(d), c);
            if (e == std::string::npos) break;
            pos = e + 1;
        }
    }
    for (const char* base : {"LOCALAPPDATA", "ProgramFiles"}) {
        const char* b = std::getenv(base);
        if (!b) continue;
        fs::path root = std::string(base) == "LOCALAPPDATA" ? fs::u8path(b) / "Programs" / "Python" : fs::u8path(b);
        std::error_code ec;
        std::vector<fs::path> dirs;
        if (fs::is_directory(root, ec))
            for (auto& e : fs::directory_iterator(root, ec))
                if (u8(e.path().filename()).rfind("Python3", 0) == 0) dirs.push_back(e.path());
        auto minor = [](const fs::path& d) { return std::atoi(u8(d.filename()).c_str() + 7); };   // Python310 -> 10
        std::sort(dirs.begin(), dirs.end(), [&](auto& a, auto& b) { return minor(a) > minor(b); });
        for (auto& d : dirs) libsIn(d, c);
    }
#else
    for (const char* v : {"3.14", "3.13", "3.12", "3.11", "3.10", "3.9", "3.8"}) {
        c.push_back(std::string("libpython") + v + ".so.1.0");
        c.push_back(std::string("libpython") + v + ".so");
    }
#ifdef __APPLE__
    for (const char* v : {"3.13", "3.12", "3.11", "3.10", "3.9"}) {
        c.push_back(std::string("/opt/homebrew/opt/python@") + v + "/Frameworks/Python.framework/Versions/" + v + "/Python");
        c.push_back(std::string("/Library/Frameworks/Python.framework/Versions/") + v + "/Python");
    }
#endif
#endif
    return c;
}

PyApi& py() {
    PyApi& P = g_py;
    if (P.tried) return P;
    P.tried = true;
    void* h = nullptr;
    std::string tried;
    for (auto& c : pythonCandidates()) {
        h = openLib(c);
        if (h && symOf(h, "Py_InitializeEx")) { P.lib = c; break; }
        tried += (tried.empty() ? "" : ", ") + c;
        h = nullptr;
    }
    if (!h) {
        P.why = tried.empty() ? "nie znaleziono biblioteki Pythona (ustaw AXIOM_PYTHON na katalog instalacji albo plik python3XY.dll / libpython3.X.so)"
                              : "nie można załadować biblioteki Pythona (" + tried + ")";
        return P;
    }
    std::string missing;
    auto get = [&](auto& fp, const char* n) {
        fp = reinterpret_cast<std::remove_reference_t<decltype(fp)>>(symOf(h, n));
        if (!fp && missing.empty()) missing = n;
    };
    get(P.InitializeEx, "Py_InitializeEx");
    get(P.IsInitialized, "Py_IsInitialized");
    get(P.ImportModule, "PyImport_ImportModule");
    get(P.GetAttrString, "PyObject_GetAttrString");
    get(P.SetAttrString, "PyObject_SetAttrString");
    get(P.HasAttrString, "PyObject_HasAttrString");
    get(P.Call, "PyObject_Call");
    get(P.CallableCheck, "PyCallable_Check");
    get(P.TupleNew, "PyTuple_New");
    get(P.TupleSetItem, "PyTuple_SetItem");
    get(P.TupleSize, "PyTuple_Size");
    get(P.TupleGetItem, "PyTuple_GetItem");
    get(P.ListNew, "PyList_New");
    get(P.ListSetItem, "PyList_SetItem");
    get(P.ListSize, "PyList_Size");
    get(P.ListGetItem, "PyList_GetItem");
    get(P.DictNew, "PyDict_New");
    get(P.DictSetItem, "PyDict_SetItem");
    get(P.DictNext, "PyDict_Next");
    get(P.LongFromLongLong, "PyLong_FromLongLong");
    get(P.LongAsLongLongAndOverflow, "PyLong_AsLongLongAndOverflow");
    get(P.LongFromString, "PyLong_FromString");
    get(P.FloatFromDouble, "PyFloat_FromDouble");
    get(P.FloatAsDouble, "PyFloat_AsDouble");
    get(P.UnicodeFromStringAndSize, "PyUnicode_FromStringAndSize");
    get(P.UnicodeAsUTF8AndSize, "PyUnicode_AsUTF8AndSize");
    get(P.BytesFromStringAndSize, "PyBytes_FromStringAndSize");
    get(P.BytesAsStringAndSize, "PyBytes_AsStringAndSize");
    get(P.BoolFromLong, "PyBool_FromLong");
    get(P.IncRef, "Py_IncRef");
    get(P.DecRef, "Py_DecRef");
    get(P.ErrOccurred, "PyErr_Occurred");
    get(P.ErrFetch, "PyErr_Fetch");
    get(P.ErrNormalize, "PyErr_NormalizeException");
    get(P.ErrClear, "PyErr_Clear");
    get(P.ObjStr, "PyObject_Str");
    get(P.ObjRepr, "PyObject_Repr");
    get(P.IsInstance, "PyObject_IsInstance");
    get(P.Type, "PyObject_Type");
    get(P.GetItem, "PyObject_GetItem");
    get(P.SetItem, "PyObject_SetItem");
    get(P.Size, "PyObject_Size");
    get(P.GetIter, "PyObject_GetIter");
    get(P.IterNext, "PyIter_Next");
    get(P.RichCompare, "PyObject_RichCompare");
    get(P.IsTrue, "PyObject_IsTrue");
    get(P.NumAdd, "PyNumber_Add");
    get(P.NumSub, "PyNumber_Subtract");
    get(P.NumMul, "PyNumber_Multiply");
    get(P.NumDiv, "PyNumber_TrueDivide");
    get(P.NumFloorDiv, "PyNumber_FloorDivide");
    get(P.NumMod, "PyNumber_Remainder");
    get(P.NumPow, "PyNumber_Power");
    get(P.NumMatMul, "PyNumber_MatrixMultiply");
    get(P.NumNeg, "PyNumber_Negative");
    get(P.AddModule, "PyImport_AddModule");
    get(P.ModuleGetDict, "PyModule_GetDict");
    get(P.RunString, "PyRun_String");
    get(P.GetVersion, "Py_GetVersion");
    P.None = symOf(h, "_Py_NoneStruct");
    P.TBool = symOf(h, "PyBool_Type");
    P.TLong = symOf(h, "PyLong_Type");
    P.TFloat = symOf(h, "PyFloat_Type");
    P.TStr = symOf(h, "PyUnicode_Type");
    P.TBytes = symOf(h, "PyBytes_Type");
    P.TList = symOf(h, "PyList_Type");
    P.TTuple = symOf(h, "PyTuple_Type");
    P.TDict = symOf(h, "PyDict_Type");
    if (!missing.empty() || !P.None || !P.TBool || !P.TDict) {
        P.why = "biblioteka Pythona " + P.lib + " nie ma funkcji " + (missing.empty() ? std::string("typów podstawowych") : missing);
        return P;
    }
#ifdef _WIN32
    // biblioteka standardowa leży obok DLL (Lib\), chyba że PYTHONHOME mówi inaczej
    if (!std::getenv("PYTHONHOME")) {
        fs::path home = fs::u8path(P.lib).parent_path();
        std::error_code ec;
        if (fs::is_directory(home / "Lib", ec)) _wputenv_s(L"PYTHONHOME", home.wstring().c_str());
    }
#endif
    if (!P.IsInitialized()) P.InitializeEx(0);   // 0: bez obsługi sygnałów (Ctrl+C zostaje przy Axiom)
    P.version = P.GetVersion();
    size_t sp = P.version.find(' ');
    if (sp != std::string::npos) P.version.resize(sp);
    P.ok = true;
    return P;
}

PyApi& need(Interp& I) {
    PyApi& P = py();
    if (!P.ok) I.raise("ImportError", "most do Pythona: " + P.why);
    return P;
}

// ---- referencje: obiekt Axiom trzyma jedną referencję Pythona i zwalnia ją w destruktorze
struct PyRef : BytesObj {
    PyObj* p;
    explicit PyRef(PyObj* o) : BytesObj(""), p(o) {}
    ~PyRef() override { if (p && g_py.ok) g_py.DecRef(p); }
};

ClassObj* g_pyCls = nullptr;

PyObj* ptrOf(const Value& v) {
    if (!(g_pyCls && isKind(v, Kind::Instance) && as<InstanceObj>(v)->cls == g_pyCls)) return nullptr;
    Value* f = as<InstanceObj>(v)->field(intern("__py__"));
    return f ? static_cast<PyRef*>(as<BytesObj>(*f))->p : nullptr;
}

// błąd Pythona -> wyjątek Axiom
[[noreturn]] void raisePy(Interp& I, const std::string& ctx) {
    PyApi& P = g_py;
    PyObj *t = nullptr, *v = nullptr, *tb = nullptr;
    P.ErrFetch(&t, &v, &tb);
    if (t) P.ErrNormalize(&t, &v, &tb);
    std::string tname = "Exception", msg;
    if (t) {
        if (PyObj* n = P.GetAttrString(t, "__name__")) {
            Py_ssize_t len = 0;
            if (const char* s = P.UnicodeAsUTF8AndSize(n, &len)) tname.assign(s, (size_t)len);
            P.DecRef(n);
        }
    }
    if (v) {
        if (PyObj* s = P.ObjStr(v)) {
            Py_ssize_t len = 0;
            if (const char* c = P.UnicodeAsUTF8AndSize(s, &len)) msg.assign(c, (size_t)len);
            P.DecRef(s);
        }
    }
    P.ErrClear();
    for (PyObj* o : {t, v, tb}) if (o) P.DecRef(o);
    static const char* direct[] = {"ValueError", "TypeError", "KeyError", "IndexError", "ZeroDivisionError", "AttributeError",
                                   "ImportError", "OverflowError", "StopIteration", "NotImplementedError", "AssertionError",
                                   "FileNotFoundError", "MemoryError", nullptr};
    std::string cls = "RuntimeError";
    for (int i = 0; direct[i]; i++) if (tname == direct[i]) cls = tname;
    if (tname == "ModuleNotFoundError") cls = "ImportError";
    std::string text = "Python " + tname + (msg.empty() ? "" : ": " + msg);
    if (!ctx.empty()) text = ctx + ": " + text;
    I.raise(cls.c_str(), text);
}

PyObj* checked(Interp& I, PyObj* r, const std::string& ctx) {
    if (!r) raisePy(I, ctx);
    return r;
}

// dokładny typ (podklasy, np. collections.Counter czy enum.IntEnum, zostają obiektami Pythona)
bool isType(PyObj* o, PyObj* t) {
    PyObj* ty = g_py.Type(o);
    bool r = ty == t;
    if (ty) g_py.DecRef(ty);
    return r;
}

Value wrap(Interp& I, PyObj* o);   // przejmuje referencję

// Axiom -> Python (nowa referencja)
PyObj* toPy(Interp& I, const Value& v, int depth = 0) {
    PyApi& P = g_py;
    if (depth > 64) I.raise("ValueError", "most do Pythona: zbyt głęboko zagnieżdżona wartość");
    if (v.isNone()) { P.IncRef(P.None); return P.None; }
    if (v.isBool()) return P.BoolFromLong(v.b ? 1 : 0);
    if (v.isInt()) return P.LongFromLongLong(v.i);
    if (v.isFloat()) return P.FloatFromDouble(v.f);
    if (PyObj* p = ptrOf(v)) { P.IncRef(p); return p; }
    if (isKind(v, Kind::BigInt)) {
        std::string s = I.str(v);
        return checked(I, P.LongFromString(s.c_str(), nullptr, 10), "int");
    }
    if (isKind(v, Kind::Str)) { auto& s = as<StrObj>(v)->s; return P.UnicodeFromStringAndSize(s.data(), (Py_ssize_t)s.size()); }
    if (isKind(v, Kind::Bytes)) { auto& s = as<BytesObj>(v)->data; return P.BytesFromStringAndSize(s.data(), (Py_ssize_t)s.size()); }
    auto seq = [&](const std::vector<Value>& items, bool tuple) {
        PyObj* r = tuple ? P.TupleNew((Py_ssize_t)items.size()) : P.ListNew((Py_ssize_t)items.size());
        for (size_t i = 0; i < items.size(); i++) {
            PyObj* x = toPy(I, items[i], depth + 1);
            if (tuple) P.TupleSetItem(r, (Py_ssize_t)i, x); else P.ListSetItem(r, (Py_ssize_t)i, x);   // kradną referencję
        }
        return r;
    };
    if (isKind(v, Kind::List)) return seq(as<ListObj>(v)->items, false);
    if (isKind(v, Kind::Tuple)) return seq(as<TupleObj>(v)->items, true);
    if (isKind(v, Kind::Dict)) {
        auto* d = as<DictObj>(v);
        PyObj* r = P.DictNew();
        for (size_t i = 0; i < d->entries.size(); i++) {
            if (!d->alive[i]) continue;
            PyObj* k = toPy(I, d->entries[i].first, depth + 1);
            PyObj* x = toPy(I, d->entries[i].second, depth + 1);
            P.DictSetItem(r, k, x);
            P.DecRef(k);
            P.DecRef(x);
        }
        return r;
    }
    if (isKind(v, Kind::Set) || isKind(v, Kind::Range) || isKind(v, Kind::Generator) || isKind(v, Kind::Query)) {
        Args a;
        a.pos.push_back(v);
        return toPy(I, I.call(I.builtins->find(intern("list"))->v, a), depth);
    }
    if (isKind(v, Kind::Matrix)) {
        auto* m = as<MatrixObj>(v);
        PyObj* r = P.ListNew((Py_ssize_t)m->r);
        for (int64_t i = 0; i < m->r; i++) {
            PyObj* row = P.ListNew((Py_ssize_t)m->c);
            for (int64_t j = 0; j < m->c; j++) P.ListSetItem(row, (Py_ssize_t)j, P.FloatFromDouble(m->d[(size_t)(i * m->c + j)]));
            P.ListSetItem(r, (Py_ssize_t)i, row);
        }
        return r;
    }
    if (gpuIsTensor(v)) {
        Args a;
        return toPy(I, I.call(I.getAttr(v, intern("to_list")), a), depth);
    }
    if (I.isCallable(v)) I.raise("TypeError", "most do Pythona: przekazywanie funkcji Axiom do Pythona nie jest obsługiwane");
    I.raise("TypeError", "most do Pythona: nie można przekazać wartości typu '" + I.typeName(v) + "'");
}

// Python -> Axiom (przejmuje referencję `o`)
Value fromPy(Interp& I, PyObj* o, int depth = 0) {
    PyApi& P = g_py;
    struct Drop { PyObj* o; ~Drop() { if (o) g_py.DecRef(o); } } drop{o};
    if (o == P.None) return Value();
    if (isType(o, P.TBool)) return Value::boolean(P.IsTrue(o) == 1);
    if (isType(o, P.TLong)) {
        int ovf = 0;
        long long x = P.LongAsLongLongAndOverflow(o, &ovf);
        if (!ovf) return Value::integer(x);
        PyObj* s = P.ObjStr(o);   // duże liczby: przez tekst do BigInt
        Py_ssize_t n = 0;
        const char* c = P.UnicodeAsUTF8AndSize(s, &n);   // osobno: kolejność obliczania argumentów
        std::string txt(c ? c : "0", c ? (size_t)n : 1);
        P.DecRef(s);
        Args a;
        a.pos.push_back(mkStr(txt));
        return I.call(I.builtins->find(intern("int"))->v, a);
    }
    if (isType(o, P.TFloat)) return Value::flt(P.FloatAsDouble(o));
    if (isType(o, P.TStr)) {
        Py_ssize_t n = 0;
        const char* s = P.UnicodeAsUTF8AndSize(o, &n);
        if (!s) raisePy(I, "str");
        return mkStr(std::string(s, (size_t)n));
    }
    if (isType(o, P.TBytes)) {
        char* s = nullptr;
        Py_ssize_t n = 0;
        P.BytesAsStringAndSize(o, &s, &n);
        return mkBytes(std::string(s, (size_t)n));
    }
    if (depth < 64 && (isType(o, P.TList) || isType(o, P.TTuple))) {
        bool tuple = isType(o, P.TTuple);
        Py_ssize_t n = tuple ? P.TupleSize(o) : P.ListSize(o);
        std::vector<Value> items;
        items.reserve((size_t)n);
        for (Py_ssize_t i = 0; i < n; i++) {
            PyObj* x = tuple ? P.TupleGetItem(o, i) : P.ListGetItem(o, i);   // pożyczona referencja
            P.IncRef(x);
            items.push_back(fromPy(I, x, depth + 1));
        }
        return tuple ? mkTuple(items) : mkList(items);
    }
    if (depth < 64 && isType(o, P.TDict)) {
        auto d = std::make_shared<DictObj>();
        Py_ssize_t pos = 0;
        PyObj *k = nullptr, *x = nullptr;
        while (P.DictNext(o, &pos, &k, &x)) {
            P.IncRef(k);
            P.IncRef(x);
            Value kv = fromPy(I, k, depth + 1);
            I.hashValue(kv);
            d->set(kv, fromPy(I, x, depth + 1));
        }
        return Value::obj(d);
    }
    drop.o = nullptr;
    return wrap(I, o);
}

Value wrap(Interp& I, PyObj* o) {
    Value v = newInst(I, g_pyCls);
    F(v, "__py__") = Value::obj(std::make_shared<PyRef>(o));
    return v;
}

PyObj* selfPtr(Interp& I, const Value& self) {
    PyObj* p = ptrOf(self);
    if (!p) I.raise("TypeError", "oczekiwano obiektu Pythona");
    return p;
}

std::string pyText(PyObj* o, bool repr) {
    PyApi& P = g_py;
    PyObj* s = repr ? P.ObjRepr(o) : P.ObjStr(o);
    if (!s) { P.ErrClear(); return "<obiekt Pythona>"; }
    Py_ssize_t n = 0;
    const char* c = P.UnicodeAsUTF8AndSize(s, &n);
    std::string r = c ? std::string(c, (size_t)n) : "<obiekt Pythona>";
    P.DecRef(s);
    return r;
}

// ---- metody PyObject
Value pGetattr(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "__getattr__");
    std::string n = I.str(a.pos[0]);
    PyObj* p = selfPtr(I, self);
    PyObj* r = g_py.GetAttrString(p, n.c_str());
    if (!r) raisePy(I, "atrybut '" + n + "'");
    return fromPy(I, r);
}
Value pSetattr(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "__setattr__");
    std::string n = I.str(a.pos[0]);
    PyObj* v = toPy(I, a.pos[1]);
    int rc = g_py.SetAttrString(selfPtr(I, self), n.c_str(), v);
    g_py.DecRef(v);
    if (rc) raisePy(I, "atrybut '" + n + "'");
    return Value();
}
Value pCall(Interp& I, Value self, Args& a) {
    PyApi& P = g_py;
    PyObj* f = selfPtr(I, self);
    PyObj* args = P.TupleNew((Py_ssize_t)a.pos.size());
    for (size_t i = 0; i < a.pos.size(); i++) P.TupleSetItem(args, (Py_ssize_t)i, toPy(I, a.pos[i]));
    PyObj* kw = nullptr;
    if (!a.kw.empty()) {
        kw = P.DictNew();
        for (auto& kv : a.kw) {
            const std::string& k = nameOf(kv.first);
            PyObj* key = P.UnicodeFromStringAndSize(k.data(), (Py_ssize_t)k.size());
            PyObj* x = toPy(I, kv.second);
            P.DictSetItem(kw, key, x);
            P.DecRef(key);
            P.DecRef(x);
        }
    }
    PyObj* r = P.Call(f, args, kw);
    P.DecRef(args);
    if (kw) P.DecRef(kw);
    if (!r) raisePy(I, "");
    return fromPy(I, r);
}
Value pGetitem(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "__getitem__");
    PyObj* k = toPy(I, a.pos[0]);
    PyObj* r = g_py.GetItem(selfPtr(I, self), k);
    g_py.DecRef(k);
    if (!r) raisePy(I, "");
    return fromPy(I, r);
}
Value pSetitem(Interp& I, Value self, Args& a) {
    argCount(I, a, 2, 2, "__setitem__");
    PyObj* k = toPy(I, a.pos[0]);
    PyObj* v = toPy(I, a.pos[1]);
    int rc = g_py.SetItem(selfPtr(I, self), k, v);
    g_py.DecRef(k);
    g_py.DecRef(v);
    if (rc) raisePy(I, "");
    return Value();
}
Value pLen(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "__len__");
    Py_ssize_t n = g_py.Size(selfPtr(I, self));
    if (n < 0) raisePy(I, "len()");
    return Value::integer((int64_t)n);
}
Value pIter(Interp& I, Value self, Args& a) {
    argCount(I, a, 0, 0, "__iter__");
    PyObj* it = checked(I, g_py.GetIter(selfPtr(I, self)), "iter()");
    auto l = mkList();
    while (PyObj* x = g_py.IterNext(it)) as<ListObj>(l)->items.push_back(fromPy(I, x));
    g_py.DecRef(it);
    if (g_py.ErrOccurred()) raisePy(I, "iteracja");
    Args b;
    b.pos.push_back(l);
    return I.call(I.builtins->find(intern("iter"))->v, b);
}
Value pRepr(Interp& I, Value self, Args&) { return mkStr(pyText(selfPtr(I, self), true)); }
Value pStr(Interp& I, Value self, Args&) { return mkStr(pyText(selfPtr(I, self), false)); }
Value pBool(Interp& I, Value self, Args&) {
    int r = g_py.IsTrue(selfPtr(I, self));
    if (r < 0) raisePy(I, "bool()");
    return Value::boolean(r == 1);
}
Value binop(Interp& I, const Value& self, const Value& other, char op, bool reflected) {
    PyApi& P = g_py;
    PyObj* a = toPy(I, self);
    PyObj* b = toPy(I, other);
    if (reflected) std::swap(a, b);
    PyObj* r = nullptr;
    switch (op) {
        case '+': r = P.NumAdd(a, b); break;
        case '-': r = P.NumSub(a, b); break;
        case '*': r = P.NumMul(a, b); break;
        case '/': r = P.NumDiv(a, b); break;
        case 'f': r = P.NumFloorDiv(a, b); break;
        case '%': r = P.NumMod(a, b); break;
        case '^': r = P.NumPow(a, b, P.None); break;
        case '@': r = P.NumMatMul(a, b); break;
        default: {   // porównania: < <= == != > >=  (Py_LT=0 ... Py_GE=5)
            int c = op == '<' ? 0 : op == 'l' ? 1 : op == '=' ? 2 : op == '!' ? 3 : op == '>' ? 4 : 5;
            r = P.RichCompare(a, b, c);
        }
    }
    P.DecRef(a);
    P.DecRef(b);
    if (!r) raisePy(I, "");
    return fromPy(I, r);
}
#define PY_OP(name, op, refl) \
    Value name(Interp& I, Value self, Args& a) { argCount(I, a, 1, 1, #name); return binop(I, self, a.pos[0], op, refl); }
PY_OP(pAdd, '+', false) PY_OP(pRAdd, '+', true) PY_OP(pSub, '-', false) PY_OP(pRSub, '-', true)
PY_OP(pMul, '*', false) PY_OP(pRMul, '*', true) PY_OP(pDiv, '/', false) PY_OP(pRDiv, '/', true)
PY_OP(pFloorDiv, 'f', false) PY_OP(pMod, '%', false) PY_OP(pPow, '^', false) PY_OP(pRPow, '^', true)
PY_OP(pMatMul, '@', false) PY_OP(pRMatMul, '@', true)
PY_OP(pLt, '<', false) PY_OP(pLe, 'l', false) PY_OP(pEq, '=', false) PY_OP(pNe, '!', false) PY_OP(pGt, '>', false) PY_OP(pGe, 'g', false)
#undef PY_OP
Value pNeg(Interp& I, Value self, Args&) { return fromPy(I, checked(I, g_py.NumNeg(selfPtr(I, self)), "")); }
Value pHash(Interp& I, Value self, Args&) { return Value::integer((int64_t)(intptr_t)selfPtr(I, self)); }

void ensureClass(Interp& I) {
    if (g_pyCls) return;
    g_pyCls = nativeClass(I, "PyObject", nullptr,
                          {{"__getattr__", pGetattr}, {"__setattr__", pSetattr}, {"__call__", pCall}, {"__getitem__", pGetitem},
                           {"__setitem__", pSetitem}, {"__len__", pLen}, {"__iter__", pIter}, {"__repr__", pRepr}, {"__str__", pStr},
                           {"__bool__", pBool}, {"__add__", pAdd}, {"__radd__", pRAdd}, {"__sub__", pSub}, {"__rsub__", pRSub},
                           {"__mul__", pMul}, {"__rmul__", pRMul}, {"__truediv__", pDiv}, {"__rtruediv__", pRDiv},
                           {"__floordiv__", pFloorDiv}, {"__mod__", pMod}, {"__pow__", pPow}, {"__rpow__", pRPow},
                           {"__matmul__", pMatMul}, {"__rmatmul__", pRMatMul}, {"__neg__", pNeg}, {"__lt__", pLt}, {"__le__", pLe},
                           {"__eq__", pEq}, {"__ne__", pNe}, {"__gt__", pGt}, {"__ge__", pGe}, {"__hash__", pHash}});
}

// ---- moduł `python`: eval / exec / import_module / available / version
PyObj* mainDict(Interp& I) {
    PyApi& P = need(I);
    PyObj* m = P.AddModule("__main__");   // pożyczona
    return P.ModuleGetDict(m);            // pożyczona
}
Value pyEval(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "python.eval");
    std::string code = I.str(a.pos[0]);
    PyObj* g = mainDict(I);
    return fromPy(I, checked(I, g_py.RunString(code.c_str(), 258 /* Py_eval_input */, g, g), "python.eval"));
}
Value pyExec(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "python.exec");
    std::string code = I.str(a.pos[0]);
    PyObj* g = mainDict(I);
    g_py.DecRef(checked(I, g_py.RunString(code.c_str(), 257 /* Py_file_input */, g, g), "python.exec"));
    return Value();
}
Value pyImportFn(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "python.import_module");
    return pyImport(I, I.str(a.pos[0]));
}
Value pyAvailable(Interp& I, Value, Args& a) { argCount(I, a, 0, 0, "python.available"); return Value::boolean(py().ok); }
Value pyVersion(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 0, "python.version");
    PyApi& P = py();
    return P.ok ? mkStr(P.version) : Value();
}
Value pyInfo(Interp& I, Value, Args& a) {
    argCount(I, a, 0, 0, "python.info");
    PyApi& P = py();
    auto d = std::make_shared<DictObj>();
    d->set(mkStr("available"), Value::boolean(P.ok));
    if (P.ok) { d->set(mkStr("version"), mkStr(P.version)); d->set(mkStr("library"), mkStr(P.lib)); }
    else d->set(mkStr("reason"), mkStr(P.why));
    return Value::obj(d);
}

} // namespace

// import py "numpy" as np  (także "os.path", "collections")
Value pyImport(Interp& I, const std::string& name) {
    PyApi& P = need(I);
    ensureClass(I);
    PyObj* m = P.ImportModule(name.c_str());
    if (!m) raisePy(I, "import py \"" + name + "\"");
    return wrap(I, m);
}

void installPython(Interp& I, const EnvRef& builtins) {
    (void)I;
    builtins->define(intern("python"), module("python", {{"eval", fn("eval", pyEval)}, {"exec", fn("exec", pyExec)},
                                                         {"import_module", fn("import_module", pyImportFn)},
                                                         {"available", fn("available", pyAvailable)}, {"version", fn("version", pyVersion)},
                                                         {"info", fn("info", pyInfo)}}));
}

} // namespace ax
