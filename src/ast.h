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
    PWild, PCapture, PValue, PSeq, PStar, PClass, POr, PAs, PMap
};

struct Node;
struct FuncDecl;
struct ClassDecl;

struct TypeNode {
    std::string name;                 // "i32", "list", "Punkt", "?" (wymiar), liczba, "fn"
    std::vector<TypeNode*> args;
    std::vector<TypeNode*> alts;      // unia A | B
    bool optional = false;            // T?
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
};

struct FuncDecl {
    std::string name;
    int nameId = -1;
    std::vector<Param> params;
    TypeNode* ret = nullptr;
    Node* body = nullptr;          // Block albo wyrażenie (exprBody)
    bool exprBody = false;
    bool isAsync = false;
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
