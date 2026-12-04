// Axiom — FFI: wywoływanie funkcji z bibliotek natywnych (C ABI).
//   extern "C" from "user32" { fun(i32) MessageBoxA(h: ptr, tekst: cstr, tytul: cstr, typ: u32); }
//   import c "mojalib.h" as m;          # deklaracje z nagłówka C, biblioteka mojalib.dll / libmojalib.so
//   import ffi; p = ffi.alloc(16); ffi.write(p, b"..."); ffi.read(p, 4); ffi.free(p);
// Obsługiwane typy: liczby całkowite, f32, f64, bool, cstr/str (UTF-8), ptr (adres jako int), bytes
// (wskaźnik do danych), none. Konwencje: Windows x64 i System V x86-64 / AArch64 (do 4+12 / 6+8 argumentów).
#include "interp.h"
#include "tools.h"
#include <cstring>
#include <map>
#include <regex>
#include <type_traits>
#include <algorithm>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace ax {

namespace {

enum class FT { Void, I8, I16, I32, I64, U8, U16, U32, U64, F32, F64, Bool, Str, Ptr };

FT ffiType(Interp& I, TypeNode* t, bool ret, const std::string& fn) {
    if (!t) return ret ? FT::Void : FT::I64;
    std::string n = t->name;
    if (n == "none" || n == "void") return FT::Void;
    if (n == "i8") return FT::I8;
    if (n == "i16") return FT::I16;
    if (n == "i32" || n == "char") return FT::I32;
    if (n == "i64" || n == "int" || n == "isize") return FT::I64;
    if (n == "u8") return FT::U8;
    if (n == "u16") return FT::U16;
    if (n == "u32") return FT::U32;
    if (n == "u64" || n == "usize") return FT::U64;
    if (n == "f32") return FT::F32;
    if (n == "f64" || n == "float") return FT::F64;
    if (n == "bool") return FT::Bool;
    if (n == "cstr" || n == "str") return FT::Str;
    if (n == "ptr" || n == "bytes" || n == "buffer") return FT::Ptr;
    I.raise("TypeError", "extern " + fn + ": typ '" + n + "' nie jest obsługiwany w FFI (liczby, cstr, ptr, bytes)");
}

std::map<std::string, void*> g_libs;

void* openLib(Interp& I, const std::string& name) {
    auto it = g_libs.find(name);
    if (it != g_libs.end()) return it->second;
    void* h = nullptr;
#ifdef _WIN32
    std::vector<std::string> cands;
    if (name.empty() || name == "c" || name == "libc" || name == "m" || name == "libm") cands = {"ucrtbase.dll", "msvcrt.dll"};
    else cands = {name, name + ".dll", "lib" + name + ".dll"};
    for (auto& c : cands) {
        int n = MultiByteToWideChar(CP_UTF8, 0, c.c_str(), -1, nullptr, 0);
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, c.c_str(), -1, &w[0], n);
        h = LoadLibraryW(w.c_str());
        if (h) break;
    }
#else
    std::vector<std::string> cands;
    if (name.empty() || name == "c" || name == "libc") cands = {"", "libc.so.6", "libc.dylib"};
    else if (name == "m" || name == "libm") cands = {"libm.so.6", "libm.dylib", ""};
    else cands = {name, "lib" + name + ".so", "lib" + name + ".dylib", name + ".so"};
    for (auto& c : cands) {
        h = dlopen(c.empty() ? nullptr : c.c_str(), RTLD_NOW);
        if (h) break;
    }
#endif
    if (!h) I.raise("OSError", "FFI: nie można załadować biblioteki '" + name + "'");
    g_libs[name] = h;
    return h;
}

void* findSym(void* lib, const std::string& sym) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, sym.c_str());
#else
    return dlsym(lib, sym.c_str());
#endif
}

uint64_t floatBits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
double bitsToDouble(uint64_t u) { double d; std::memcpy(&d, &u, 8); return d; }
uint64_t doubleBits(double d) { uint64_t u; std::memcpy(&u, &d, 8); return u; }

// Wywołanie z argumentami jako 64-bitowe słowa; isFloat[i] mówi, czy argument idzie w rejestrze XMM.
// Zwraca surowe 64 bity wyniku z RAX albo XMM0.
#ifdef _WIN32
// Windows x64: argumenty pozycyjne (1-4 w RCX/RDX/R8/R9 albo XMM0-3), dalsze na stosie jako 8 bajtów.
template <int K> struct W64 {};
using U = uint64_t;
using Rest = U;   // argumenty 5+ (stos): bity są przekazywane bez względu na typ
template <class A, class B, class C, class D, class R>
R call4(void* f, U a, U b, U c, U d, const U* r) {
    auto cv = [](U x, auto tag) { using T = decltype(tag); if constexpr (std::is_same_v<T, double>) return bitsToDouble(x); else return x; };
    using F = R (*)(A, B, C, D, Rest, Rest, Rest, Rest, Rest, Rest, Rest, Rest, Rest, Rest, Rest, Rest);
    return ((F)f)(cv(a, A{}), cv(b, B{}), cv(c, C{}), cv(d, D{}), r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11]);
}
template <class R>
R dispatch(void* f, const std::vector<U>& v, const std::vector<bool>& fl) {
    U a[4] = {0, 0, 0, 0};
    U rest[12] = {0};
    for (size_t i = 0; i < v.size(); i++) (i < 4 ? a[i] : rest[i - 4]) = v[i];
    int mask = 0;
    for (size_t i = 0; i < 4 && i < fl.size(); i++) if (fl[i]) mask |= 1 << i;
    using D = double;
    switch (mask) {
        case 0: return call4<U, U, U, U, R>(f, a[0], a[1], a[2], a[3], rest);
        case 1: return call4<D, U, U, U, R>(f, a[0], a[1], a[2], a[3], rest);
        case 2: return call4<U, D, U, U, R>(f, a[0], a[1], a[2], a[3], rest);
        case 3: return call4<D, D, U, U, R>(f, a[0], a[1], a[2], a[3], rest);
        case 4: return call4<U, U, D, U, R>(f, a[0], a[1], a[2], a[3], rest);
        case 5: return call4<D, U, D, U, R>(f, a[0], a[1], a[2], a[3], rest);
        case 6: return call4<U, D, D, U, R>(f, a[0], a[1], a[2], a[3], rest);
        case 7: return call4<D, D, D, U, R>(f, a[0], a[1], a[2], a[3], rest);
        case 8: return call4<U, U, U, D, R>(f, a[0], a[1], a[2], a[3], rest);
        case 9: return call4<D, U, U, D, R>(f, a[0], a[1], a[2], a[3], rest);
        case 10: return call4<U, D, U, D, R>(f, a[0], a[1], a[2], a[3], rest);
        case 11: return call4<D, D, U, D, R>(f, a[0], a[1], a[2], a[3], rest);
        case 12: return call4<U, U, D, D, R>(f, a[0], a[1], a[2], a[3], rest);
        case 13: return call4<D, U, D, D, R>(f, a[0], a[1], a[2], a[3], rest);
        case 14: return call4<U, D, D, D, R>(f, a[0], a[1], a[2], a[3], rest);
        default: return call4<D, D, D, D, R>(f, a[0], a[1], a[2], a[3], rest);
    }
}
const size_t kMaxArgs = 16;
#else
// System V: liczby całkowite w kolejnych rejestrach ogólnych, zmiennoprzecinkowe w kolejnych XMM,
// niezależnie od pozycji — przekazujemy je pogrupowane (do 6 całkowitych i 8 zmiennoprzecinkowych).
using U = uint64_t;
template <class R>
R dispatch(void* f, const std::vector<U>& v, const std::vector<bool>& fl) {
    U i[6] = {0};
    double d[8] = {0};
    size_t ni = 0, nd = 0;
    for (size_t k = 0; k < v.size(); k++) {
        if (fl[k]) { if (nd < 8) d[nd++] = bitsToDouble(v[k]); }
        else if (ni < 6) i[ni++] = v[k];
    }
    using F = R (*)(U, U, U, U, U, U, double, double, double, double, double, double, double, double);
    return ((F)f)(i[0], i[1], i[2], i[3], i[4], i[5], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
}
const size_t kMaxArgs = 14;
#endif

}   // namespace

Value ffiCall(Interp& I, FuncDecl* d, const std::vector<Value>& args) {
    static std::map<FuncDecl*, void*> cache;
    void* fp;
    auto it = cache.find(d);
    if (it != cache.end()) fp = it->second;
    else {
        void* lib = openLib(I, d->externLib);
        fp = findSym(lib, d->name);
        if (!fp) I.raise("AttributeError", "FFI: brak funkcji '" + d->name + "' w bibliotece '" + (d->externLib.empty() ? "C" : d->externLib) + "'");
        cache[d] = fp;
    }
    std::vector<Param> params;
    for (auto& p : d->params) if (p.kind == ParamKind::Normal) params.push_back(p);
    bool variadic = false;
    for (auto& p : d->params) if (p.kind == ParamKind::Star) variadic = true;
    if (args.size() < params.size() || (!variadic && args.size() > params.size()))
        I.raise("TypeError", d->name + "() przyjmuje " + std::to_string(params.size()) + " argumentów, podano " + std::to_string(args.size()));
    if (args.size() > kMaxArgs) I.raise("TypeError", "FFI: za dużo argumentów (" + std::to_string(args.size()) + ")");
    std::vector<uint64_t> raw;
    std::vector<bool> isF;
    std::vector<std::string> keep;   // teksty muszą żyć do końca wywołania
    keep.reserve(args.size());
    for (size_t i = 0; i < args.size(); i++) {
        FT t = i < params.size() ? ffiType(I, params[i].type, false, d->name) : (args[i].isFloat() ? FT::F64 : isKind(args[i], Kind::Str) ? FT::Str : FT::I64);
        const Value& v = args[i];
        auto num = [&]() -> double {
            if (v.isNum()) return v.num();
            I.raise("TypeError", "FFI " + d->name + ": argument " + std::to_string(i + 1) + " musi być liczbą, nie '" + I.typeName(v) + "'");
        };
        switch (t) {
            case FT::F64: raw.push_back(doubleBits(num())); isF.push_back(true); break;
            case FT::F32: raw.push_back(floatBits((float)num())); isF.push_back(true); break;
            case FT::Str:
                if (v.isNone()) { raw.push_back(0); isF.push_back(false); break; }
                if (isKind(v, Kind::Bytes)) keep.push_back(as<BytesObj>(v)->data);
                else keep.push_back(I.str(v));
                raw.push_back((uint64_t)(uintptr_t)keep.back().c_str());
                isF.push_back(false);
                break;
            case FT::Ptr:
                if (v.isNone()) raw.push_back(0);
                else if (isKind(v, Kind::Bytes)) raw.push_back((uint64_t)(uintptr_t)as<BytesObj>(v)->data.data());
                else if (isKind(v, Kind::Matrix)) raw.push_back((uint64_t)(uintptr_t)as<MatrixObj>(v)->d.data());
                else raw.push_back((uint64_t)(int64_t)num());
                isF.push_back(false);
                break;
            case FT::Void: I.raise("TypeError", "FFI: parametr nie może mieć typu none");
            default:
                if (v.isBool()) raw.push_back(v.b ? 1 : 0);
                else raw.push_back((uint64_t)(int64_t)num());
                isF.push_back(false);
        }
    }
    FT rt = ffiType(I, d->ret, true, d->name);
    std::fflush(stdout);
    if (rt == FT::F64 || rt == FT::F32) {
        double r = dispatch<double>(fp, raw, isF);
        if (rt == FT::F32) { uint64_t b = doubleBits(r); float f; uint32_t lo = (uint32_t)b; std::memcpy(&f, &lo, 4); return Value::flt(f); }
        return Value::flt(r);
    }
    uint64_t r = dispatch<uint64_t>(fp, raw, isF);
    switch (rt) {
        case FT::Void: return Value();
        case FT::I8: return Value::integer((int8_t)r);
        case FT::I16: return Value::integer((int16_t)r);
        case FT::I32: return Value::integer((int32_t)r);
        case FT::U8: return Value::integer((uint8_t)r);
        case FT::U16: return Value::integer((uint16_t)r);
        case FT::U32: return Value::integer((uint32_t)r);
        case FT::Bool: return Value::boolean((uint8_t)r != 0);
        case FT::Str: return r ? mkStr((const char*)(uintptr_t)r) : Value();
        default: return Value::integer((int64_t)r);
    }
}

// ---------------------------------------------------------------- moduł ffi
namespace {
void* ptrArg(Interp& I, const Args& a, size_t i, const char* fn) {
    const Value& v = a.pos.at(i);
    if (v.isInt()) return (void*)(uintptr_t)v.i;
    I.raise("TypeError", std::string(fn) + "(): wskaźnik musi być liczbą całkowitą (adresem)");
}
Value fAlloc(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "alloc");
    int64_t n = argInt(I, a, 0, "alloc");
    if (n < 0) I.raise("ValueError", "alloc(): rozmiar ujemny");
    void* p = std::calloc((size_t)std::max<int64_t>(1, n), 1);
    if (!p) I.raise("MemoryError", "alloc(): brak pamięci");
    return Value::integer((int64_t)(uintptr_t)p);
}
Value fFree(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "free"); std::free(ptrArg(I, a, 0, "free")); return Value(); }
Value fRead(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 2, "read");
    auto* p = (const char*)ptrArg(I, a, 0, "read");
    int64_t n = argInt(I, a, 1, "read");
    if (!p || n < 0) I.raise("ValueError", "read(): niepoprawny wskaźnik lub rozmiar");
    return mkBytes(std::string(p, (size_t)n));
}
Value fWrite(Interp& I, Value, Args& a) {
    argCount(I, a, 2, 3, "write");
    auto* p = (char*)ptrArg(I, a, 0, "write");
    if (!isKind(a.pos[1], Kind::Bytes)) I.raise("TypeError", "write(): dane muszą być bytes");
    const std::string& d = as<BytesObj>(a.pos[1])->data;
    int64_t off = a.pos.size() > 2 ? argInt(I, a, 2, "write") : 0;
    std::memcpy(p + off, d.data(), d.size());
    return Value::integer((int64_t)d.size());
}
Value fString(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "string");
    auto* p = (const char*)ptrArg(I, a, 0, "string");
    return p ? mkStr(p) : Value();
}
Value fAddress(Interp& I, Value, Args& a) {   // adres danych bytes / macierzy (ważny, dopóki obiekt żyje)
    argCount(I, a, 1, 1, "address");
    const Value& v = a.pos[0];
    if (isKind(v, Kind::Bytes)) return Value::integer((int64_t)(uintptr_t)as<BytesObj>(v)->data.data());
    if (isKind(v, Kind::Matrix)) return Value::integer((int64_t)(uintptr_t)as<MatrixObj>(v)->d.data());
    I.raise("TypeError", "address(): oczekiwano bytes lub macierzy");
}
Value fLoad(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "load");
    return Value::integer((int64_t)(uintptr_t)openLib(I, argStr(I, a, 0, "load")));
}
}   // namespace

Value ffiModule(Interp& I) {
    (void)I;
    auto m = std::make_shared<ModuleObj>("ffi");
    for (auto& f : std::initializer_list<std::pair<const char*, NativeFn>>{
             {"alloc", fAlloc}, {"free", fFree}, {"read", fRead}, {"write", fWrite}, {"string", fString}, {"address", fAddress}, {"load", fLoad}})
        m->natives[intern(f.first)] = mkBuiltin(f.first, f.second);
    return Value::obj(m);
}

// ---------------------------------------------------------------- import c "nagłówek.h" as m
// Prosty parser prototypów: `typ nazwa(typ a, typ b);` (bez makr, struktur przez wartość i wskaźników do funkcji).
namespace {
TypeNode* cType(std::string t) {
    auto* n = new TypeNode();
    auto has = [&](const char* w) { return std::regex_search(t, std::regex(std::string("\\b") + w + "\\b")); };
    bool ptr = t.find('*') != std::string::npos;
    bool uns = has("unsigned") || t.find("uint") != std::string::npos || has("size_t");
    if (ptr) n->name = (has("char") && std::count(t.begin(), t.end(), '*') == 1) ? "cstr" : "ptr";
    else if (has("void")) n->name = "none";
    else if (has("double")) n->name = "f64";
    else if (has("float")) n->name = "f32";
    else if (has("bool") || has("_Bool")) n->name = "bool";
    else if (has("char") || t.find("int8_t") != std::string::npos) n->name = uns ? "u8" : "i8";
    else if (has("short") || t.find("int16_t") != std::string::npos) n->name = uns ? "u16" : "i16";
    else if (has("long") || t.find("int64_t") != std::string::npos || has("size_t") || has("intptr_t") || has("ssize_t"))
#ifdef _WIN32
        n->name = (std::regex_search(t, std::regex("long\\s+long")) || t.find("int64_t") != std::string::npos || has("size_t") || has("intptr_t"))
                      ? (uns ? "u64" : "i64") : (uns ? "u32" : "i32");   // long = 32 bity na Windows
#else
        n->name = uns ? "u64" : "i64";
#endif
    else n->name = uns ? "u32" : "i32";
    return n;
}
}   // namespace

Value importCHeader(Interp& I, const std::string& header, const std::string& alias) {
    std::string path = header, lib;
    size_t colon = header.find('|');   // "nagłówek.h|biblioteka" — jawna biblioteka
    if (colon != std::string::npos) { path = header.substr(0, colon); lib = header.substr(colon + 1); }
    static const char* stdHeaders[] = {"math.h", "stdlib.h", "string.h", "stdio.h", "ctype.h", "time.h", nullptr};
    bool isStd = false;
    for (int i = 0; stdHeaders[i]; i++) if (path == stdHeaders[i]) isStd = true;
    std::string src;
    if (isStd) {   // najczęstsze funkcje standardowe bez czytania nagłówków systemowych
        src = "double sin(double); double cos(double); double tan(double); double sqrt(double); double pow(double, double);"
              "double exp(double); double log(double); double fabs(double); double floor(double); double ceil(double);"
              "double atan2(double, double); double hypot(double, double); int abs(int); int rand(void); void srand(unsigned int);"
              "size_t strlen(const char*); int atoi(const char*); double atof(const char*); int puts(const char*);"
              "int toupper(int); int tolower(int); long long time(void*);";
        if (lib.empty()) lib = "c";
    } else {
        std::string full = path;
        if (!readAllFile(full, src) && !readAllFile(I.scriptDir + "/" + path, src)) I.raise("ImportError", "import c: nie znaleziono nagłówka '" + path + "'");
        if (lib.empty()) {
            size_t s = path.find_last_of("/\\"), d = path.rfind('.');
            lib = path.substr(s == std::string::npos ? 0 : s + 1, d == std::string::npos ? std::string::npos : d - (s == std::string::npos ? 0 : s + 1));
            if (!I.scriptDir.empty()) {
                std::string local = I.scriptDir + "/" + lib;
#ifdef _WIN32
                std::FILE* f = openFileUtf8(local + ".dll", "rb");
#else
                std::FILE* f = openFileUtf8("lib" + local + ".so", "rb");
#endif
                if (f) { std::fclose(f); lib = local; }
            }
        }
    }
    // usuwamy komentarze i dyrektywy preprocesora
    src = std::regex_replace(src, std::regex("/\\*[\\s\\S]*?\\*/"), " ");
    src = std::regex_replace(src, std::regex("//[^\\n]*"), " ");
    src = std::regex_replace(src, std::regex("#[^\\n]*"), " ");
    src = std::regex_replace(src, std::regex("\\b(extern|__declspec\\([^)]*\\)|__cdecl|__stdcall|WINAPI|API|EXPORT|static|inline)\\b"), " ");
    auto mod = std::make_shared<ModuleObj>(alias);
    mod->env = newEnv(I.builtins, true);
    std::regex proto("([A-Za-z_][\\w\\s\\*]*?[\\s\\*])([A-Za-z_]\\w*)\\s*\\(([^()]*)\\)\\s*;");
    int count = 0;
    for (auto it = std::sregex_iterator(src.begin(), src.end(), proto); it != std::sregex_iterator(); ++it) {
        std::string ret = (*it)[1].str(), name = (*it)[2].str(), params = (*it)[3].str();
        if (ret.find("typedef") != std::string::npos || ret.find("struct") != std::string::npos) continue;
        auto* fd = new FuncDecl();
        fd->name = name;
        fd->nameId = intern(name);
        fd->noBody = true;
        fd->isExtern = true;
        fd->externLib = lib;
        fd->ret = cType(ret);
        if (fd->ret->name == "none") fd->ret = nullptr;
        std::string p = std::regex_replace(params, std::regex("^\\s+|\\s+$"), "");
        if (!p.empty() && p != "void") {
            size_t st = 0;
            int idx = 0;
            for (;;) {
                size_t e = p.find(',', st);
                std::string one = p.substr(st, e == std::string::npos ? std::string::npos : e - st);
                Param pr;
                if (one.find("...") != std::string::npos) pr.kind = ParamKind::Star;
                pr.name = intern("a" + std::to_string(idx++));
                if (pr.kind == ParamKind::Normal) {
                    // nazwa parametru (ostatni identyfikator) nie jest częścią typu
                    std::smatch m;
                    std::string typ = one;
                    if (std::regex_match(one, m, std::regex("(.*[\\s\\*])([A-Za-z_]\\w*)\\s*(\\[\\])?\\s*")) && m[1].str().find_first_not_of(" \t") != std::string::npos) {
                        std::string base = m[1].str();
                        bool onlyQual = std::regex_match(base, std::regex("\\s*(const|unsigned|signed|struct)?\\s*"));
                        if (!onlyQual) typ = base + (m[3].matched ? "*" : "");
                    }
                    pr.type = cType(typ);
                }
                fd->params.push_back(pr);
                if (e == std::string::npos) break;
                st = e + 1;
            }
        }
        mod->env->define(fd->nameId, Value::obj(std::make_shared<FunctionObj>(fd, mod->env)));
        count++;
    }
    if (!count) I.raise("ImportError", "import c: w nagłówku '" + path + "' nie znaleziono deklaracji funkcji");
    return Value::obj(mod);
}

} // namespace ax
