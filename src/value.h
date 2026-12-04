// Axiom — reprezentacja wartości w czasie wykonania.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <functional>

namespace ax {

// ---------------------------------------------------------------- nazwy (interning)
int intern(const std::string& s);
const std::string& nameOf(int id);

struct Object;
using Ref = std::shared_ptr<Object>;

struct Value {
    enum class T : uint8_t { None, Bool, Int, Float, Obj };
    T t = T::None;
    union { bool b; int64_t i; double f; };
    Ref o;

    Value() : i(0) {}
    static Value none() { return Value(); }
    static Value boolean(bool v) { Value x; x.t = T::Bool; x.b = v; return x; }
    static Value integer(int64_t v) { Value x; x.t = T::Int; x.i = v; return x; }
    static Value flt(double v) { Value x; x.t = T::Float; x.f = v; return x; }
    static Value obj(Ref r) { Value x; x.t = T::Obj; x.o = std::move(r); return x; }

    bool isNone() const { return t == T::None; }
    bool isBool() const { return t == T::Bool; }
    bool isInt() const { return t == T::Int; }
    bool isFloat() const { return t == T::Float; }
    bool isNum() const { return t == T::Int || t == T::Float || t == T::Bool; }
    bool isObj() const { return t == T::Obj; }
    double num() const { return t == T::Float ? f : t == T::Int ? (double)i : (double)b; }
};

enum class Kind : uint8_t {
    Str, List, Tuple, Dict, Set, Range, Function, Builtin, BoundMethod, Class,
    Instance, Module, Query, Task, File, Group, Thunk, TypeAlias, Cell, Complex, Bytes, Property, Matrix, Slice, BigInt, Generator
};

struct Object {
    Kind kind;
    explicit Object(Kind k) : kind(k) {}
    virtual ~Object() = default;
};

// ---------------------------------------------------------------- kontenery
struct TypeNode;
struct Env;
using EnvRef = std::shared_ptr<Env>;

// Typ elementów kolekcji generycznej (List<int>, Dict<str, Osoba>, Set<T>).
struct TypeTag {
    TypeNode* type;
    EnvRef env;            // środowisko, w którym nazwy typu są rozwiązywane
    std::string canon;     // postać kanoniczna (porównania List<int> == List<int>)
};
using TagRef = std::shared_ptr<TypeTag>;

struct StrObj : Object {
    std::string s;
    explicit StrObj(std::string v) : Object(Kind::Str), s(std::move(v)) {}
};

struct ComplexObj : Object {
    double re, im;
    ComplexObj(double r, double i) : Object(Kind::Complex), re(r), im(i) {}
};

// Macierz f64 (wierszami): mat[1, 2; 3, 4]. isBool: wynik porównania / maska logiczna.
// im: części urojone (macierz zespolona); puste = macierz rzeczywista. Kod, który czyta tylko d,
// musi odrzucić macierz zespoloną (toM / vecOf robią to same), żeby nie zgubić części urojonej.
struct MatrixObj : Object {
    int64_t r, c;
    std::vector<double> d;
    std::vector<double> im;
    bool isBool = false;
    MatrixObj(int64_t rows, int64_t cols) : Object(Kind::Matrix), r(rows), c(cols), d((size_t)(rows * cols), 0.0) {}
};

// Wycinek w indeksie wielowymiarowym: A[0:2, :]
struct SliceObj : Object {
    Value lo, hi, step;
    SliceObj() : Object(Kind::Slice) {}
};

// Liczba całkowita poza zakresem i64 (podstawa 10^9, cyfry od najmniej znaczącej).
struct BigIntObj : Object {
    bool neg = false;
    std::vector<uint32_t> mag;
    BigIntObj() : Object(Kind::BigInt) {}
};

struct BytesObj : Object {
    std::string data;
    explicit BytesObj(std::string d) : Object(Kind::Bytes), data(std::move(d)) {}
};

struct ListObj : Object {
    std::vector<Value> items;
    TagRef elem;           // List<T>: typ elementów (pusty = lista dynamiczna)
    ListObj() : Object(Kind::List) {}
};

struct TupleObj : Object {
    std::vector<Value> items;
    std::vector<int> names;   // puste albo nazwy pól (-1 = brak) — krotki nazwane / rekordy anonimowe
    TupleObj() : Object(Kind::Tuple) {}
};

struct ValueHash { size_t operator()(const Value& v) const; };
struct ValueEq { bool operator()(const Value& a, const Value& b) const; };

struct DictObj : Object {
    std::vector<std::pair<Value, Value>> entries;  // kolejność wstawiania
    std::vector<bool> alive;
    std::unordered_map<Value, size_t, ValueHash, ValueEq> index;
    size_t count = 0;
    TagRef keyT, valT;     // Dict<K, V>
    DictObj() : Object(Kind::Dict) {}
    Value* find(const Value& k);
    void set(const Value& k, const Value& v);
    bool erase(const Value& k);
    void clear() { entries.clear(); alive.clear(); index.clear(); count = 0; }
    template <class F> void each(F f) const {
        for (size_t i = 0; i < entries.size(); i++) if (alive[i]) f(entries[i].first, entries[i].second);
    }
};

struct SetObj : Object {
    DictObj d;  // wartości ignorowane
    TagRef elem;           // Set<T>
    SetObj() : Object(Kind::Set) {}
};

struct RangeObj : Object {
    int64_t start, stop, step;
    RangeObj(int64_t a, int64_t b, int64_t s) : Object(Kind::Range), start(a), stop(b), step(s) {}
    int64_t length() const {
        if (step > 0) return start < stop ? (stop - start + step - 1) / step : 0;
        return start > stop ? (start - stop - step - 1) / (-step) : 0;
    }
};

// ---------------------------------------------------------------- funkcje
struct Node;
struct FuncDecl;
struct ClassDecl;
struct Interp;

using TypeBindings = std::vector<std::pair<int, Value>>;   // T -> typ (TypeAlias lub klasa)

struct Args {
    std::vector<Value> pos;
    std::vector<std::pair<int, Value>> kw;
    const Value* getKw(int name) const {
        for (auto& p : kw) if (p.first == name) return &p.second;
        return nullptr;
    }
};

using NativeFn = Value (*)(Interp&, Value self, Args& a);

struct ClassObj;

struct FunctionObj : Object {
    FuncDecl* decl;
    EnvRef closure;
    ClassObj* owner = nullptr;   // klasa, w której zdefiniowano metodę (dla super())
    TypeBindings typeBindings;   // fun f<T>: jawnie podane argumenty typu (f<int>)
    std::vector<Value> overloads; // zestaw przeciążeń (8.1): niepusty = ten obiekt tylko wybiera wariant
    std::vector<Value> attributes; // atrybuty (@Nazwa(...) z klasą pochodną Attribute)
    FunctionObj(FuncDecl* d, EnvRef c) : Object(Kind::Function), decl(d), closure(std::move(c)) {}
};

struct BuiltinObj : Object {
    std::string name;
    NativeFn fn;
    Value data;   // dane dodatkowe (np. argument dekoratora)
    BuiltinObj(std::string n, NativeFn f) : Object(Kind::Builtin), name(std::move(n)), fn(f) {}
};

struct BoundMethodObj : Object {
    Value self;
    Value fn;
    BoundMethodObj(Value s, Value f) : Object(Kind::BoundMethod), self(std::move(s)), fn(std::move(f)) {}
};

// ---------------------------------------------------------------- klasy
enum class ClassFlavor : uint8_t { Class, Struct, Interface, Enum, Variant, Builtin };

struct FieldInfo {
    int name;
    TypeNode* type = nullptr;
    Node* deflt = nullptr;
    bool readonly = false;   // readonly / prop { get; }: przypisanie tylko w konstruktorze
    std::vector<Value> attributes;   // @Atrybut przed deklaracją pola
};

struct ClassObj : Object {
    std::string name;
    ClassFlavor flavor = ClassFlavor::Class;
    std::vector<ClassObj*> bases;
    std::vector<Ref> baseRefs;            // utrzymuje bazy przy życiu
    std::vector<ClassObj*> mro;
    std::unordered_map<int, Value> attrs; // metody i atrybuty klasy
    std::vector<FieldInfo> fields;        // pola zadeklarowane (struct / class)
    std::vector<Value> attributes;        // atrybuty klasy (@Nazwa(...) z klasą pochodną Attribute)
    EnvRef defEnv;                        // środowisko definicji (wartości domyślne pól)
    int builtinKind = -1;                 // dla typów wbudowanych: Kind lub specjalne
    NativeFn ctor = nullptr;              // konstruktor wbudowany (int(), str()...)
    std::vector<int> interfaceMethods;    // dla interface
    std::vector<Value> enumMembers;       // dla enum (warianty bez danych)
    int variantArity = 0;                 // dla wariantu enum z danymi
    ClassObj* enumOwner = nullptr;
    // typy generyczne
    std::vector<int> typeParams;              // class Box<T>: [T]
    std::vector<TypeNode*> typeConstraints;   // <T: Ograniczenie>
    ClassObj* genericBase = nullptr;          // Box<int> -> Box
    TypeBindings typeBindings;                // Box<int>: T -> int
    std::unordered_map<std::string, Value> specs;   // pamięć podręczna Box<int>, Box<str>...
    TypeBindings allBindings;                 // wszystkie powiązania z MRO (cache)
    bool bindingsBuilt = false;
    EnvRef typeEnv;                           // defEnv + powiązania typów (cache)
    ClassObj* builtinBase = nullptr;          // class X(list): typ wbudowany, którego wartość obiekt opakowuje
    // modyfikatory składowych (zadeklarowanych w tej klasie)
    std::unordered_map<int, uint8_t> memberAccess;   // 1 protected, 2 private
    std::unordered_set<int> staticNames;             // pola statyczne (atrybuty klasy)
    std::unordered_map<int, uint8_t> setAccess;      // prop x { get; private set; }
    bool anyAccess = false;                          // ta klasa lub baza ma składowe niepubliczne
    explicit ClassObj(std::string n) : Object(Kind::Class), name(std::move(n)) {}
    const Value* lookup(int attr) const;
    bool isSubclassOf(const ClassObj* other) const;
};

struct InstanceObj : Object {
    ClassObj* cls;
    Ref clsRef;
    std::vector<std::pair<int, Value>> fields;
    std::vector<std::string> traceback;   // tylko dla wyjątków
    InstanceObj(ClassObj* c, Ref cr) : Object(Kind::Instance), cls(c), clsRef(std::move(cr)) {}
    Value* field(int name) {
        for (auto& f : fields) if (f.first == name) return &f.second;
        return nullptr;
    }
    void setField(int name, Value v) {
        for (auto& f : fields) if (f.first == name) { f.second = std::move(v); return; }
        fields.emplace_back(name, std::move(v));
    }
};

// prop nazwa: T { get { ... } set { ... } } — akcesory to metody (FunctionObj z niejawnym this)
struct PropertyObj : Object {
    Value getter, setter;
    uint8_t setAccess = 0;   // private set / protected set
    PropertyObj() : Object(Kind::Property) {}
};

struct ModuleObj : Object {
    std::string name;
    EnvRef env;
    std::unordered_map<int, Value> natives;  // moduły wbudowane
    ModuleObj(std::string n) : Object(Kind::Module), name(std::move(n)) {}
};

// ---------------------------------------------------------------- zapytania (LINQ)
enum class QOp : uint8_t {
    Where, Select, SelectMany, OrderBy, ThenBy, Distinct, DistinctBy, Take, Skip, TakeWhile,
    SkipWhile, TakeLast, SkipLast, Reverse, Concat, Union, Intersect, Difference, Zip, Enumerate,
    Chunk, Window, Flatten, GroupBy, Join, GroupJoin, OfType
};

struct QueryStep {
    QOp op;
    Value f1, f2, f3, f4;
    int64_t n = 0;
    bool desc = false;
};

struct QueryObj : Object {
    Value source;
    std::vector<QueryStep> steps;
    bool parallel = false;
    bool ordered = false;
    bool gpu = false;                // parallel(device = gpu): agregaty tensora liczone na GPU
    int threads = 0;
    QueryObj() : Object(Kind::Query) {}
};

struct ThunkObj : Object {      // wyrażenie zapytania (from ... select) obliczane leniwie
    Node* query;
    EnvRef env;
    ThunkObj(Node* q, EnvRef e) : Object(Kind::Thunk), query(q), env(std::move(e)) {}
};

struct GroupObj : Object {
    Value key;
    std::vector<Value> items;
    GroupObj() : Object(Kind::Group) {}
};

struct TaskObj : Object {
    Value result;
    Value error;
    bool failed = false;
    bool done = true;               // false: zadanie jeszcze działa (planista, sched.cpp)
    bool observed = false;          // wynik / wyjątek został odebrany (await, join, gather)
    bool cancelRequested = false;
    std::string name;
    std::shared_ptr<void> rt;       // stan wykonania (włókno, stos wywołań)
    TaskObj() : Object(Kind::Task) {}
};

struct FileObj : Object {
    std::FILE* fp = nullptr;
    std::string path, mode;
    FileObj() : Object(Kind::File) {}
    ~FileObj() override { if (fp) std::fclose(fp); }
};

struct TypeAliasObj : Object {
    TypeNode* type;
    std::string name;
    EnvRef env;            // gdzie rozwiązywać nazwy w typie (parametry generyczne)
    TypeAliasObj(std::string n, TypeNode* t, EnvRef e = nullptr) : Object(Kind::TypeAlias), type(t), name(std::move(n)), env(std::move(e)) {}
};

// ---------------------------------------------------------------- pomocnicze
inline Kind kindOf(const Value& v) { return v.o->kind; }
inline bool isKind(const Value& v, Kind k) { return v.t == Value::T::Obj && v.o->kind == k; }
template <class T> T* as(const Value& v) { return static_cast<T*>(v.o.get()); }

Value mkStr(std::string s);
Value mkList(std::vector<Value> items = {});
Value mkTuple(std::vector<Value> items = {});
Value mkDict();
Value mkBuiltin(const char* name, NativeFn fn);

// UTF-8
std::vector<uint32_t> utf8Decode(const std::string& s);
std::string utf8Encode(const std::vector<uint32_t>& cps, size_t from = 0, size_t to = SIZE_MAX);
void utf8Append(std::string& out, uint32_t cp);
size_t utf8Length(const std::string& s);

} // namespace ax
