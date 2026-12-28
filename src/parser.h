// Axiom — parser (rekurencyjny zstępujący).
#pragma once
#include "ast.h"
#include "lexer.h"
#include <vector>
#include <string>

namespace ax {

class Parser {
public:
    Parser(std::vector<Token> toks, std::string file);
    Node* parseProgram();
    Node* parseSingleExpr();   // dla f-stringów i REPL

private:
    std::vector<Token> t;
    size_t p = 0;
    std::string file;
    bool noBrace = false;               // w nagłówku if/while/for: '{' otwiera blok, nie słownik
    int allowNoBody = 0;                // interface / extern: def bez ciała
    bool inExtern = false;
    bool classBody = false;             // bezpośrednio w ciele klasy: wolno użyć met / con
    std::vector<size_t> splitAngles;    // tokeny '>>' rozdzielone na '>' '>' (do cofnięcia przy wycofaniu)
    std::vector<FuncDecl*> funcs;       // stos funkcji (yield, global, nonlocal, this)

public:
    bool lenientEnd = false;            // REPL: ostatnia instrukcja może nie mieć ';'

private:
    bool isFuncKw(size_t k = 0) const { return isKw("fun", k) || isKw("met", k) || isKw("con", k) || isKw("def", k); }
    bool inMethod() const { for (auto* f : funcs) if (f->isMethod) return true; return false; }

    const Token& peek(size_t k = 0) const { return t[std::min(p + k, t.size() - 1)]; }
    const Token& next() { const Token& r = t[p]; if (p < t.size() - 1) p++; return r; }
    bool isOp(const char* s, size_t k = 0) const { auto& x = peek(k); return x.type == Tok::Op && x.text == s; }
    bool isKw(const char* s, size_t k = 0) const { auto& x = peek(k); return x.type == Tok::Keyword && x.text == s; }
    bool isId(const char* s, size_t k = 0) const { auto& x = peek(k); return x.type == Tok::Ident && x.text == s; }
    bool isNL(size_t k = 0) const { return peek(k).type == Tok::Newline; }
    bool acceptOp(const char* s) { if (isOp(s)) { next(); return true; } return false; }
    bool acceptKw(const char* s) { if (isKw(s)) { next(); return true; } return false; }
    void expectOp(const char* s, const char* ctx = nullptr);
    void expectKw(const char* s);
    int expectIdent(const char* what = "identyfikator");
    void skipNL() { while (isNL()) next(); }
    bool kwAfterNL(const char* kw);           // pomija NL, jeśli dalej jest dane słowo kluczowe
    bool identAfterNL(const char* id);
    [[noreturn]] void fail(const std::string& msg) const;
    [[noreturn]] void failAt(const Token& tk, const std::string& msg) const;
    Node* mk(NK k, const Token& tk) const { return new Node(k, tk.line, tk.col); }
    Node* mk(NK k) const { return mk(k, peek()); }

    // instrukcje
    Node* parseStatement();
    Node* parseBlock(bool scoped = true);
    void endSimpleStatement();
    Node* parseIf();
    Node* parseWhile(int label);
    Node* parseFor(int label, bool parallel);
    Node* parseTry();
    Node* parseWith();
    Node* parseMatch(bool asExpr);
    Node* parseFuncDef(std::vector<Node*> decorators, bool isAsync);
    Node* parseClassDef(std::vector<Node*> decorators, ClassKind kind);
    Node* parseEnumDef(std::vector<Node*> decorators);
    Node* parseImport();
    Node* parseFromImport();
    Node* parseExtern();
    Node* parseSimple();
    Node* parseDecl();
    void parseParams(FuncDecl* fd, const char* close);
    void parseNeeds(FuncDecl* fd);           // needs net, db
    uint8_t lambdaNeeds() const { return funcs.empty() ? NEED_ALL : funcs.back()->needs; }
    void skipTypeParams();
    void parseTypeParams(std::vector<int>& names, std::vector<TypeNode*>& constraints);
    TypeNode* parseConstraint();                                                   // A + B
    void parseWhere(std::vector<int>& names, std::vector<TypeNode*>& constraints); // where T: A, U: B
    Node* parseMember();                                                           // modyfikatory w ciele klasy
    Node* parseProp(const Token& tk);                                              // prop x: T { get ... set ... }
    Node* makeAccessor(const Token& tk, const std::string& name, TypeNode* type, bool setter, const FuncDecl* needs);
    Node* parseShortLambda();                                                      // x => ..., (a, b) => ...
    bool shortLambdaAhead() const;

    // typy
    TypeNode* parseType();
    TypeNode* parseOptType();
    TypeNode* parseBaseType();
    void expectCloseAngle();

    // wyrażenia
    Node* parseExpr();
    Node* parseExprList(bool allowStar);
    Node* parseExprOrStar();
    Node* parseTernary();
    Node* parseCoalesce();
    Node* parseOr();
    Node* parseAnd();
    Node* parseNot();
    Node* parseComparison();
    Node* parseBitOr();
    Node* parseBitXor();
    Node* parseBitAnd();
    Node* parseShift();
    Node* parseRange();
    Node* parseArith();
    Node* parseTerm();
    Node* parseTermOps();
    void rewriteRecord(size_t start);
    void rewriteRecords();
    struct EndCtx { Node* obj; int dim; std::vector<Node*> counts; };
    std::vector<EndCtx> endCtx;          // słowo `end` w indeksie: A[end], A[end - 1, :]
    Node* parseUnary();
    Node* parsePower();
    Node* parseAwait();
    Node* parsePostfix();
    Node* parsePrimary();
    Node* parseCond();                       // warunek nagłówka (noBrace)
    Node* parseParenthesized();
    Node* parseListLiteral();
    Node* parseDictLiteral();
    Node* parseSetLiteral(const Token& start);
    void parseCompFors(Node* comp);
    Node* parseTargetList();
    Node* parseCallArgs(Node* callee, const Token& tk);
    Node* parseSubscript(Node* obj, const Token& tk);
    Node* parseLambda();
    Node* parseIfExpr();
    Node* parseQuery(bool parallel);
    Node* parseFString(const Token& tk);
    Node* wrapPlaceholder(Node* e);

    // wzorce
    Node* parsePattern();
    Node* parseOrPattern();
    Node* parseClosedPattern();

    void inferTupleNames(Node* tup);
};

Node* parseSource(const std::string& src, const std::string& file, bool lenientEnd = false);

} // namespace ax
