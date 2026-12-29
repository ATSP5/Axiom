// Axiom — drzewo składni abstrakcyjnej.
#pragma once
#include <string>
#include <vector>
#include <unordered_set>
#include <cstdint>

namespace ax {

enum class NK : uint8_t {
    // wyrażenia
    Int, Float, Str, FStr, FmtPart, None, True, False, Ellipsis, Name,
    Tuple, List, Dict, Set, ListComp, SetComp, DictComp, GenComp, CompFor,
    Attr, Index, Slice, Call, ArgPos, ArgKw, ArgStar, ArgDStar,
    Unary, Binary, Compare, And, Or, Not, Coalesce, Ternary, Lambda,
    IfExpr, MatchExpr, DoBlock, Range, Await, Spawn, Walrus, Starred, GenericInst,
    Query, QFrom, QWhere, QLet, QJoin, QOrder, QDistinct, QTake, QSkip, QSelect, QGroup,
    // instrukcje
    ExprStmt, Assign, AugAssign, Decl, Return, Raise, Break, Continue, Pass, Global, Nonlocal,
    Defer, Import, ImportFrom, If, While, For, Try, Except, With, WithItem, Match, Case,
    FuncDef, ClassDef, Block, TypeAliasDef, Yield, Test, PropDef, MatLit,
    // wzorce
    PWild, PCapture, PValue, PSeq, PStar, PClass, POr, PAs, PMap,
    Move,                    // move x — oddanie własności zmiennej (check.cpp)
    Last_ = Move
};

// Zależności od świata zewnętrznego deklarowane przez funkcję: fun f() needs net, db { ... }
enum Need : uint8_t { NEED_NET = 1, NEED_DB = 2, NEED_FS = 4, NEED_PROC = 8, NEED_ENV = 16, NEED_FFI = 32, NEED_ALL = 0xFF };
uint8_t needByName(const std::string& s);          // 0 = nieznana
std::string needNames(uint8_t mask);               // "net, db"

// Tryb parametru: zwykły tylko czyta obiekt wywołującego, mut może go zmieniać, move przejmuje go na własność.
enum class ParamMode : uint8_t { Read, Mut, Move };

struct Node;
struct FuncDecl;
struct ClassDecl;

struct TypeNode {
    std::string name;                 // "i32", "list", "Punkt", "?" (wymiar), liczba, "fn"
    std::vector<TypeNode*> args;
    std::vector<TypeNode*> alts;      // unia A | B
    bool optional = false;            // T?
    uint8_t code = 0;                 // rodzaj typu dla szybkiego sprawdzania (fast.h: TypeCode)
    int id = -1;                      // interned nazwa typu użytkownika (TC_NAMED)
};

struct Node {
    NK k;
    int line = 0, col = 0;
    int op = 0;                // operator (indeks w tablicy operatorów) / flagi
    int name = -1;             // nazwa (interned)
    int name2 = -1;
    int64_t ival = 0;
    double fval = 0;
    std::string s;
    Node *a = nullptr, *b = nullptr, *c = nullptr, *d = nullptr;
    std::vector<Node*> list, list2;
    std::vector<int> names;    // np. nazwy elementów krotki, operatory porównań, flagi desc
    TypeNode* type = nullptr;
    FuncDecl* fn = nullptr;
    ClassDecl* cls = nullptr;
    bool flag = false;
    bool flag2 = false;
    // pamięć podręczna interpretera (fast.h), nie część składni
    uint8_t mark = 0;
    uint8_t cacheKind = 0;     // rodzaj obiektu, dla którego zapamiętano cfn
    uint8_t scope = 0;         // blok: czy potrzebuje własnego zasięgu (fast.h: ScopeMode)
    uint8_t yields = 0;        // zawiera yield: 1 nie, 2 tak (gen.cpp)
    int hint = -1;             // pozycja zmiennej w zasięgu
    const void* cval = nullptr;             // gotowa wartość stałej (const Value*)
    void (*cfn)() = nullptr;                // metoda typu wbudowanego
    Node(NK kind, int l, int c_) : k(kind), line(l), col(c_) {}
};

enum class ParamKind : uint8_t { Normal, Star, DStar };

struct Param {
    int name = -1;
    TypeNode* type = nullptr;
    Node* deflt = nullptr;
    ParamKind kind = ParamKind::Normal;
    bool kwOnly = false;
    bool posOnly = false;
    ParamMode mode = ParamMode::Read;
    int line = 0, col = 0;         // miejsce na `mut` (axiom check --fix)
};

struct FuncDecl {
    std::string name;
    int nameId = -1;
    std::vector<Param> params;
    TypeNode* ret = nullptr;
    Node* body = nullptr;          // Block albo wyrażenie (exprBody)
    bool exprBody = false;
    bool isAsync = false;
    uint8_t genSteps = 0;          // generator bez włókna: 1 tak, 2 nie (gen.cpp)
    bool genPlain = false;         // ... z samymi zwykłymi parametrami, bez parametrów typu
    bool hasYield = false;
    bool noBody = false;           // deklaracja (interface / extern)
    bool isExtern = false;
    std::string externLib;         // extern "C" from "biblioteka"
    bool isMethod = false;         // met / con: niejawny pierwszy parametr `this`
    bool isCtor = false;           // con
    std::string extendType;        // fun str.krzycz() — metoda rozszerzająca typu `extendType`
    int access = 0;                // 0 public, 1 protected, 2 private
    std::vector<int> typeParams;   // fun f<T, U>
    std::vector<TypeNode*> typeConstraints;
    std::vector<Node*> decorators;
    std::unordered_set<int> globals, nonlocals;
    int line = 0;
    int8_t simple = -1;            // fast.h: computeSimple
    uint8_t vmState = 0;           // vm.cpp: 1 przetłumaczona, 2 zostaje w interpreterze drzewa
    void* vm = nullptr;            // VmCode
    uint8_t needs = 0;             // zależności (Need); lambda dziedziczy je po otaczającej funkcji
    bool hasNeeds = false;         // klauzula needs jest w źródle
    int needsLine = 0, needsCol = 0;   // miejsce na nazwy zależności (axiom check --fix)
};

enum class ClassKind : uint8_t { Class, Struct, Interface, Enum };

struct VariantDecl {
    int name;
    int arity = 0;
    std::vector<TypeNode*> types;
    Node* value = nullptr;
};

struct ClassDecl {
    std::string name;
    int nameId = -1;
    ClassKind kind = ClassKind::Class;
    std::vector<Node*> bases;      // argumenty (wyrażenia)
    Node* body = nullptr;          // Block
    std::vector<Node*> decorators;
    std::vector<VariantDecl> variants;
    std::vector<int> typeParams;   // class Box<T>
    std::vector<TypeNode*> typeConstraints;
    int line = 0;
};

// Operatory binarne / jednoargumentowe / porównania
enum BinOp : int {
    OP_ADD = 1, OP_SUB, OP_MUL, OP_DIV, OP_FLOORDIV, OP_MOD, OP_POW, OP_MATMUL,
    OP_BAND, OP_BOR, OP_BXOR, OP_SHL, OP_SHR,
    OP_NEG, OP_POS, OP_INV,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE, OP_IN, OP_NOTIN, OP_IS, OP_ISNOT,
    OP_EMUL, OP_EDIV, OP_EPOW          // .*  ./  .^  (element po elemencie)
};

const char* opName(int op);

} // namespace ax
