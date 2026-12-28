// Axiom — interpreter drzewa składni (etap 1: Axiom Core).
#pragma once
#include "value.h"
#include "ast.h"
#include "coro.h"
#include <string>
#include <vector>
#include <functional>
#include <unordered_map>
#include <map>
#include <set>
#include <unordered_set>

namespace ax {

// środowisko (Env, Var): value.h
inline EnvRef newEnv(const EnvRef& parent, bool boundary = false) {
    EnvRef e(envAlloc());
    e->parent = parent;
    e->boundary = boundary;
    if (parent) { e->file = parent->file; e->module = parent->module; }
    return e;
}

// ---------------------------------------------------------------- wyjątki i sygnały
struct AxThrow { Value exc; };
enum class Sig : uint8_t { None, Break, Continue, Return };
struct ControlSignal { Sig sig; };
struct ExitRequest { int code; };

struct Frame {
    FunctionObj* fn;
    Value self;
    int callLine;
    const std::string* callFile;
    EnvRef env = nullptr;   // debugger: zasięg ostatnio wykonywanej instrukcji w tej ramce
};

// Generator (funkcja z yield): ciało działa leniwie na własnym włóknie; w czasie zawieszenia
// jego ramki, bloki defer i obsługiwane wyjątki są przechowywane tutaj.
struct GeneratorObj : Object {
    std::shared_ptr<Coroutine> co;
    std::string name;
    Value current, sent;
    bool finished = false, running = false;
    std::vector<Frame> frames;
    std::vector<std::vector<std::pair<Node*, EnvRef>>*> defers;
    std::vector<Value> handling;
    GeneratorObj() : Object(Kind::Generator) {}
};

// Debugger (dap.cpp): wywoływany przed każdą instrukcją, gdy aktywny.
using DebugHook = void (*)(Node* s, const EnvRef& env);
extern DebugHook g_debugHook;
// Wyjście programu przekierowane (debugger: zdarzenia output zamiast stdout).
// zgłoszenie wyjątku (debugger: zatrzymanie na wyjątku); uncaught = poza blokami try
using RaiseHook = void (*)(const Value& exc, bool uncaught);
extern RaiseHook g_raiseHook;
using OutputHook = void (*)(const std::string& text, bool isErr);
// input() pod debugerem: odpowiedź z konsoli debugowania (false = brak danych)
using InputHook = bool (*)(const std::string& prompt, std::string& line);
extern InputHook g_inputHook;
extern OutputHook g_outputHook;
int runDebugAdapter(Interp& I);

// ---------------------------------------------------------------- interpreter
struct Interp {
    Interp();

    // stan
    std::vector<Frame> frames;
    int curLine = 0;
    const std::string* curFile = nullptr;
    Sig sig = Sig::None;
    int sigLabel = -1;
    Value retVal;
    std::vector<Value> handling;
    std::vector<GeneratorObj*> genStack;   // aktywne (wykonujące się) generatory
    bool genNext(GeneratorObj* g, const Value& sent, Value& out);
    // class X(list) / X(dict) / X(str)...: wartość typu wbudowanego przechowywana w obiekcie
    Value* backing(const Value& v) {
        if (!isKind(v, Kind::Instance)) return nullptr;
        auto* inst = as<InstanceObj>(v);
        if (!inst->cls->builtinBase) return nullptr;
        static const int id = intern("__wartosc__");
        return inst->field(id);
    }
    std::vector<std::vector<std::pair<Node*, EnvRef>>*> deferStack;
    EnvRef builtins;
    std::unordered_map<std::string, Value> modules;
    std::vector<std::string> searchPaths;
    std::unordered_map<std::string, std::unordered_map<int, Value>> extensions;   // fun str.krzycz(): typ -> nazwa -> funkcja
    std::unordered_map<std::string, std::pair<std::string, std::string>> packages;   // pakiety projektu: nazwa -> (plik wejściowy, katalog src)
    std::vector<std::string> argv;
    std::string selfExe;                  // ścieżka interpretera (sys.executable)
    // profiler (axiom prof): czasy funkcji
    struct ProfEntry { std::string name, file; int line = 0; int64_t calls = 0; double total = 0, self = 0; int active = 0; };
    bool profiling = false;
    int tryDepth = 0;                     // zagnieżdżenie bloków try (debugger: wyjątki nieobsłużone)
    void notifyRaise(const Value& exc);
    bool asAttribute(const Value& dec, Value& out);   // dekorator będący atrybutem (pochodna Attribute)
    // pokrycie kodu (axiom test --coverage, coverage.cpp)
    bool coverage = false;
    std::unordered_map<std::string, std::set<int>> covLines;
    std::unordered_map<std::string, std::map<int, int64_t>> covHits;
    std::unordered_map<FuncDecl*, ProfEntry> prof;
    std::vector<double> profChild;        // czas wywołań zagnieżdżonych (dla czasu własnego)
    void profReport(size_t top, const std::string& sortBy);
    std::string scriptDir;
    bool replMode = false;

    // klasy wbudowane
    std::unordered_map<std::string, ClassObj*> classes;
    std::vector<Ref> classRefs;
    ClassObj* cls(const char* name) { return classes.at(name); }
    ClassObj* typeOf(const Value& v);

    // testy: test "nazwa" { ... } (axiom test)
    struct PendingTest { Node* node; EnvRef env; const std::string* file; };
    bool testMode = false;
    std::vector<PendingTest> pendingTests;
    int propTrials = 100;              // testy własności (proptest.cpp): --trials, --seed
    uint64_t propSeed = 0;
    std::string runProperty(Node* test, const EnvRef& env, const std::string& name, const std::string& path);
    int runTests(const std::vector<std::string>& files, const std::string& filter, const std::string& junitPath);

    // uruchamianie
    int runFile(const std::string& path);
    Value runModuleSource(const std::string& src, const std::string& file, const EnvRef& env);
    EnvRef makeModuleEnv(const std::string& file, ModuleObj* mod);
    Value importModule(const std::string& dotted, int level);

    // wykonywanie
    Sig exec(Node* s, const EnvRef& env);
    Sig execRaw(Node* s, const EnvRef& env);      // bez obsługi ControlSignal (robi to execStatements / exec)
    Sig execInner(Node* s, const EnvRef& env);
    Sig execAssign(Node* s, const EnvRef& env);
    Sig execAugAssign(Node* s, const EnvRef& env);
    void replEcho(const Value& v);
    Sig execBlock(Node* blk, const EnvRef& env, bool newScope);
    Sig execStatements(Node* blk, const EnvRef& env);
    Value blockValue(Node* blk, const EnvRef& env);
    Value eval(Node* e, const EnvRef& env);
    Value evalSlow(Node* e, const EnvRef& env);
    Value evalBinary(Node* e, const EnvRef& env);
    Value evalCompare(Node* e, const EnvRef& env);
    Value evalAttr(Node* e, const EnvRef& env);
    Value evalIndex(Node* e, const EnvRef& env);
    Value evalLogic(Node* e, const EnvRef& env);
    Sig execTry(Node* s, const EnvRef& env);
    Sig execWith(Node* s, size_t idx, const EnvRef& env);
    Sig execFor(Node* s, const EnvRef& env);
    Sig execWhile(Node* s, const EnvRef& env);
    Value execMatch(Node* s, const EnvRef& env, bool asExpr, Sig* sigOut);
    void execClassDef(Node* s, const EnvRef& env);
    void execImport(Node* s, const EnvRef& env);
    void execImportFrom(Node* s, const EnvRef& env);
    bool matchPattern(Node* p, const Value& v, const EnvRef& env);

    // zmienne
    Value lookup(int name, const EnvRef& env, Node* at);
    void assignName(int name, Value v, const EnvRef& env);
    void assignNameAt(Node* at, Value v, const EnvRef& env);   // z podpowiedzią pozycji zmiennej
    void assignTarget(Node* target, const Value& v, const EnvRef& env, bool defineLocal = false);
    void unpack(Node* target, const Value& v, const EnvRef& env, bool defineLocal);

    // wywołania
    Value call(const Value& f, Args& a);
    Value call0(const Value& f) { Args a; return call(f, a); }
    Value call1(const Value& f, Value x);
    Value call2(const Value& f, Value x, Value y) { Args a; a.pos.push_back(std::move(x)); a.pos.push_back(std::move(y)); return call(f, a); }
    Value callFunction(FunctionObj* f, Args& a, const Value* self);
    Value runFunctionBody(FunctionObj* f, FuncDecl* d, const EnvRef& env, const Value& selfV);
    // przeciążanie (8.1)
    std::string signatureKey(FuncDecl* d, const EnvRef& env);
    Value defineFunction(FuncDecl* fd, const EnvRef& env, Value f);
    FunctionObj* resolveOverload(FunctionObj* set, Args& a, const Value* self);
    int overloadScore(FunctionObj* f, const std::vector<Value>& pos, Args& a);
    int argScore(const Value& v, TypeNode* t, const EnvRef& env);
    Value classMember(ClassObj* c, const Value& m);
    Value callMethod(const Value& obj, int name, Args& a);
    Value instantiate(ClassObj* c, const Ref& cref, Args& a);
    Value evalCall(Node* e, const EnvRef& env);
    Value evalCallSlow(Node* e, const EnvRef& env);
    // funkcja prosta (fast.h): argumenty trafiają od razu do zasięgu wywołania
    Value callSimple(FunctionObj* f, Node* callNode, const EnvRef& env, const Value* self, int accessName = -1);
    // Zależności (needs) sprawdza przed uruchomieniem check.cpp. Tu tylko to, czego nie widać statycznie:
    // metody obiektów o nieznanym typie i funkcje pobrane z modułu inną drogą niż `moduł.nazwa`.
    size_t needsFloor = 0;             // ramki poniżej należą do kodu, który importuje moduł
    uint8_t callerNeeds() const { return frames.size() <= needsFloor ? NEED_ALL : frames.back().fn->decl->needs; }
    void checkNeeds(const FuncDecl* d) { if (d->needs && !d->isCtor && (d->needs & ~callerNeeds())) needsError(d->needs, d->name); }
    [[noreturn]] void needsError(uint8_t needs, const std::string& what);
    // szuka źródła modułu Axiom (lib/, AXIOM_PATH, pakiety, katalog pliku); false = nie znaleziono
    bool findModule(const std::string& dotted, int level, const std::string* fromFile, std::string& path, std::string& src);
    Value finishSimple(FunctionObj* f, const EnvRef& ne, size_t off);
    void buildArgs(Node* call, const EnvRef& env, Args& a);
    bool isCallable(const Value& v);

    // atrybuty i indeksy
    Value getAttr(const Value& obj, int name);
    bool tryGetAttr(const Value& obj, int name, Value& out);
    void setAttr(const Value& obj, int name, const Value& v);
    Value getItem(const Value& obj, const Value& key);
    Value getSlice(const Value& obj, const Value& lo, const Value& hi, const Value& step);
    void setItem(const Value& obj, const Value& key, const Value& v);
    void delItem(const Value& obj, const Value& key);
    const Value* findInstanceMethod(InstanceObj* inst, int name);
    bool hasMethod(const Value& v, int name);

    // operatory
    Value binop(int op, const Value& a, const Value& b, bool inplace = false);
    Value unop(int op, const Value& a);
    bool truthy(const Value& v);
    bool equals(const Value& a, const Value& b);
    int compare(const Value& a, const Value& b);
    bool contains(const Value& container, const Value& item);
    bool identical(const Value& a, const Value& b);
    size_t hashValue(const Value& v);

    // iteracja
    void iterate(const Value& v, const std::function<bool(const Value&)>& f);
    std::vector<Value> toVector(const Value& v);
    int64_t length(const Value& v);

    // tekst
    std::string str(const Value& v);
    std::string repr(const Value& v);
    std::string format(const Value& v, const std::string& spec);
    std::string typeName(const Value& v);

    // typy
    bool isInstance(const Value& v, ClassObj* c);
    Value coerce(const Value& v, TypeNode* t, const EnvRef& env, const char* what);
    bool checkType(const Value& v, TypeNode* t, const EnvRef& env, Value* converted);
    Value zeroValue(TypeNode* t);

    // typy generyczne (generics.cpp)
    Value anyType();
    Value aliasForClass(ClassObj* c, const Ref& ref);
    std::string canonType(TypeNode* t, const EnvRef& env, int depth = 0, bool display = false);
    std::string bindingCanon(const Value& binding);
    bool matchesBinding(const Value& x, const Value& binding, Value* conv);
    ClassObj* resolveClass(TypeNode* t, const EnvRef& env, int depth = 0);
    void checkConstraint(const std::string& owner, int param, TypeNode* constraint, const EnvRef& cenv, const Value& binding);
    const TypeBindings& classBindings(ClassObj* c);
    EnvRef classTypeEnv(ClassObj* c);
    TagRef makeTag(const Value& binding);
    Value checkElem(const TagRef& tag, const Value& v, const char* what);
    Value specialize(const Value& target, const std::vector<TypeNode*>& targs, const EnvRef& env);
    void bindFunctionTypes(FunctionObj* f, std::vector<Value>& pos, Args& a, const EnvRef& env);

    // niejawne `this` w metodach (generics.cpp)
    bool thisMember(Env* e, int name, Value& out);
    bool assignThisField(Env* e, int name, const Value& v);
    void warnFieldTypo(Env* e, int name);
    // modyfikatory dostępu, właściwości, pola statyczne (members.cpp)
    ClassObj* currentClass();
    void checkAccess(ClassObj* c, int name, ClassObj* from);
    bool accessOk(ClassObj* c, int name, ClassObj* from);   // jak checkAccess, ale bez zgłaszania błędu
    bool isCtorContext(ClassObj* cls);
    bool setStatic(ClassObj* c, int name, const Value& v);
    Value inferCtorTypes(ClassObj* c, const Ref& cref, Args& a);
    Value specializeBound(const Value& target, const std::vector<Value>& binds);
    std::unordered_set<std::string> warned;            // ostrzeżenia już wypisane (plik:linia:nazwa)
    void warn(const std::string& msg);

    // wyjątki
    [[noreturn]] void raise(const char* clsName, const std::string& msg);
    [[noreturn]] void raiseValue(Value exc);
    Value makeException(ClassObj* c, const std::string& msg);
    void addTrace(Value& exc, const std::string& line);
    std::string location() const;
    std::string formatException(const Value& exc);

    // zapytania (query.cpp)
    Value evalQueryExpr(Node* q, const EnvRef& env);
    std::vector<Value> runThunk(ThunkObj* t);
    std::vector<Value> materialize(QueryObj* q);
    Value queryMethod(const Value& self, int name, Args& a, bool& found);
    Value makeQuery(const Value& source);

    // moduły wbudowane (builtins.cpp)
    void installBuiltins();
    Value nativeModule(const std::string& name);
    bool builtinMethod(const Value& obj, int name, NativeFn& out);

    void checkRecursion();
};

extern Interp* g_interp;

// pomocnicze dla funkcji natywnych
int64_t argInt(Interp& I, const Args& a, size_t i, const char* fn);
double argNum(Interp& I, const Args& a, size_t i, const char* fn);
const std::string& argStr(Interp& I, const Args& a, size_t i, const char* fn);
void argCount(Interp& I, const Args& a, size_t lo, size_t hi, const char* fn);
std::string fmtFloat(double d);
std::string strUpper(const std::string& s);
std::string strLower(const std::string& s);
std::FILE* openFileUtf8(const std::string& path, const char* mode);

// i18n (i18n.cpp): komunikaty są pisane po polsku; przy AXIOM_LANG=en tłumaczone na angielski
bool langEnglish();
void setLanguage(const std::string& lang);
inline const char* L(const char* pl, const char* en) { return langEnglish() ? en : pl; }
std::string tr(const std::string& msg);

// liczby zespolone (complex.cpp)
Value mkComplex(double re, double im);
bool isComplex(const Value& v);
std::string complexRepr(double re, double im);
bool complexBinop(Interp& I, int op, const Value& a, const Value& b, Value& out);
Value complexUnop(Interp& I, int op, const Value& a);
double complexAbs(const Value& v);
bool complexAttr(Interp& I, const Value& v, int name, Value& out);
bool complexMath(Interp& I, const std::string& n, const Value& x, Value& out);
void installComplex(Interp& I, const EnvRef& builtins);

// bytes (bytes.cpp)
Value mkBytes(std::string d);
std::string bytesRepr(const std::string& d);
bool bytesMethod(int name, NativeFn& out);
Value strEncode(Interp& I, const std::string& s, Args& a);
void installBytes(Interp& I, const EnvRef& builtins);

// macierze (matrix.cpp)
Value mkMatrix(int64_t r, int64_t c, double fill);
std::string matrixRepr(Interp& I, const Value& v);
Value matrixLiteral(Interp& I, const std::vector<std::vector<Value>>& rows);
bool matrixTruthy(const Value& v);
bool matrixBinop(Interp& I, int op, const Value& a, const Value& b, Value& out);
Value matrixUnop(Interp& I, int op, const Value& a);
Value matrixMap(Interp& I, const Value& v, double (*f)(double));
Value matrixGetItem(Interp& I, const Value& v, const Value& key);
void matrixSetItem(Interp& I, const Value& v, const Value& key, const Value& val);
std::vector<Value> matrixIterate(const Value& v);
int64_t matrixLength(const Value& v);
bool matrixMethod(int name, NativeFn& out);
bool matrixAttr(Interp& I, const Value& v, int name, Value& out);
bool matrixEquals(const Value& a, const Value& b);
// macierze zespolone: część 'r' rzeczywista, 'i' urojona, 'c' sprzężenie, 'a' moduł, 'g' kąt
Value matrixPart(Interp& I, const Value& v, char which);
Value matrixComplex(Interp& I, const Value& re, const Value& im);   // complex(A, B)
bool matrixIsComplex(const Value& v);
void installMatrix(Interp& I, const EnvRef& builtins);
void installJit(Interp& I, const EnvRef& builtins);   // jit.cpp
void installCompat(Interp& I, const EnvRef& builtins);    // compat.cpp
Value strPercent(Interp& I, const Value& fmt, const Value& arg);
std::string printfFormat(Interp& I, const std::string& fmt, const std::vector<Value>& args, const Value* mapping, const char* what);
Value sysStream(Interp& I, bool err);
bool writeToFileObject(Interp& I, const Value& file, const std::string& text);
Value copyModule(Interp& I);
void installNumeric(Interp& I, const EnvRef& builtins);   // numeric.cpp, numeric2.cpp
bool numericMethod(int name, NativeFn& out);

// liczby całkowite dowolnej precyzji (bigint.cpp)
std::string bigToString(const Value& v);
double bigToDouble(const Value& v);
Value parseBigInt(const std::string& digits, int base);
bool bigBinop(Interp& I, int op, const Value& a, const Value& b, Value& out);
Value bigNeg(const Value& a);
Value bigAbs(const Value& a);
int bigCompare(const Value& a, const Value& b);
size_t bigHash(const Value& v);

// biblioteka standardowa cz. 2 (stdlib2.cpp)
Value stdlib2Module(Interp& I, const std::string& name);
void extendNativeModule(Interp& I, const std::string& name, const Value& mod);
std::string secureRandomBytes(size_t n);
Value tomlParseText(Interp& I, const std::string& src);
std::string tomlDumpText(Interp& I, const Value& d);

Value compressModule(Interp& I, const std::string& name);   // compress.cpp: zlib, gzip, zipfile
Value reflectModule(Interp& I);                             // reflect.cpp
Value netModule(Interp& I, const std::string& name);
Value sqliteModule(Interp& I, const std::string& name);     // sqlite.cpp: sqlite3 (biblioteka systemowa)        // net.cpp: socket, http

// pokrycie kodu (coverage.cpp)
void coverageCollect(Interp& I, Node* prog, const std::string& file);
void coverageHit(Interp& I, const std::string* file, int line);
int coverageReport(Interp& I, const std::string& lcovPath, const std::vector<std::string>& excludeDirs);

// menedżer pakietów (pkg.cpp)
std::string setupProject(Interp& I, const std::string& start);
std::string projectMain(Interp& I, const std::string& root);
int toolPkg(Interp& I, const std::string& cmd, const std::vector<std::string>& args);

// planista zadań (sched.cpp)
Value schedSpawn(Interp& I, std::function<Value()> body, const std::string& name);
Value schedAwait(Interp& I, const Value& task);
void schedWait(Interp& I, const std::function<bool()>& pred, double wakeAt);
void schedSleep(Interp& I, double seconds);
void schedDrain(Interp& I);
bool schedActive();
Value schedGather(Interp& I, Args& a);
Value taskMethod(Interp& I, const Value& self, const std::string& name, Args& a, bool& found);
void installSched(Interp& I, const EnvRef& builtins);
Value schedModule(Interp& I);

// biblioteka standardowa (stdlib.cpp)
Value stdlibModule(Interp& I, const std::string& name);
Value plotModule(Interp& I);   // plot.cpp: moduł wykres / pyplot
// FFI (ffi.cpp)
Value ffiCall(Interp& I, FuncDecl* d, const std::vector<Value>& args);
Value ffiModule(Interp& I);
Value importCHeader(Interp& I, const std::string& header, const std::string& alias);

} // namespace ax
