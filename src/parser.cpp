#include "parser.h"
#include "value.h"
#include "interp.h"
#include <unordered_set>

namespace ax {

const char* opName(int op) {
    switch (op) {
        case OP_ADD: return "+"; case OP_SUB: return "-"; case OP_MUL: return "*"; case OP_DIV: return "/";
        case OP_FLOORDIV: return "//"; case OP_MOD: return "%"; case OP_POW: return "^"; case OP_MATMUL: return "@";
        case OP_BAND: return "&"; case OP_BOR: return "|"; case OP_BXOR: return "xor"; case OP_SHL: return "<<";
        case OP_SHR: return ">>"; case OP_NEG: return "-"; case OP_POS: return "+"; case OP_INV: return "~";
        case OP_EQ: return "=="; case OP_NE: return "!="; case OP_LT: return "<"; case OP_LE: return "<=";
        case OP_GT: return ">"; case OP_GE: return ">="; case OP_IN: return "in"; case OP_NOTIN: return "not in";
        case OP_IS: return "is"; case OP_ISNOT: return "is not";
        case OP_EMUL: return ".*"; case OP_EDIV: return "./"; case OP_EPOW: return ".^";
    }
    return "?";
}

static const std::unordered_set<std::string> kQueryClauses = {
    "where", "select", "orderby", "join", "let", "group", "distinct", "take", "skip"
};

Parser::Parser(std::vector<Token> toks, std::string f) : t(std::move(toks)), file(std::move(f)) { rewriteRecords(); }

void Parser::fail(const std::string& msg) const { failAt(peek(), msg); }
void Parser::failAt(const Token& tk, const std::string& msg) const { throw SyntaxError(msg, file, tk.line, tk.col); }

static std::string tokDesc(const Token& tk) {
    switch (tk.type) {
        case Tok::End: return "koniec pliku";
        case Tok::Newline: return "nowa linia";
        case Tok::Int: case Tok::Float: return L("liczba", "number");
        case Tok::String: case Tok::FString: return L("tekst", "string");
        default: return "'" + tk.text + "'";
    }
}

void Parser::expectOp(const char* s, const char* ctx) {
    if (!acceptOp(s)) {
        std::string m = std::string("oczekiwano '") + s + "'";
        if (ctx) m += std::string(" ") + ctx;
        fail(m + ", napotkano " + tokDesc(peek()));
    }
}
void Parser::expectKw(const char* s) {
    if (!acceptKw(s)) fail(std::string("oczekiwano '") + s + "', napotkano " + tokDesc(peek()));
}
int Parser::expectIdent(const char* what) {
    if (peek().type != Tok::Ident) fail(std::string("oczekiwano: ") + what + ", napotkano " + tokDesc(peek()));
    return intern(next().text);
}
bool Parser::kwAfterNL(const char* kw) {
    size_t k = 0;
    while (isNL(k)) k++;
    if (isKw(kw, k)) { p += k; return true; }
    return false;
}
bool Parser::identAfterNL(const char* id) {
    size_t k = 0;
    while (isNL(k)) k++;
    if (isId(id, k)) { p += k; return true; }
    return false;
}

// ======================================================================= program / bloki
Node* Parser::parseProgram() {
    Node* blk = mk(NK::Block);
    for (;;) {
        while (isNL() || isOp(";")) next();
        if (peek().type == Tok::End) break;
        blk->list.push_back(parseStatement());
    }
    return blk;
}

Node* Parser::parseSingleExpr() {
    skipNL();
    Node* e = parseExprList(false);
    skipNL();
    if (peek().type != Tok::End) fail("nieoczekiwany token " + tokDesc(peek()) + " w wyrażeniu");
    return e;
}

Node* Parser::parseBlock(bool scoped) {
    skipNL();
    Node* blk = mk(NK::Block);
    blk->flag = scoped;
    expectOp("{", "otwierające blok");
    bool saved = noBrace; noBrace = false;
    for (;;) {
        while (isNL() || isOp(";")) next();
        if (isOp("}")) { next(); break; }
        if (peek().type == Tok::End) fail("niezamknięty blok — brak '}'");
        blk->list.push_back(parseStatement());
    }
    noBrace = saved;
    return blk;
}

// Instrukcję kończy ';'. Wyjątek: instrukcja tuż przed '}' (np. `{ return x + 1 }`).
void Parser::endSimpleStatement() {
    if (acceptOp(";")) return;
    if (isOp("}")) return;
    if (peek().type == Tok::End && lenientEnd) return;
    // błąd zgłaszamy za ostatnim tokenem instrukcji, nie na początku następnej linii
    const Token& prev = t[p > 0 ? p - 1 : 0];
    int col = prev.col;
    if (prev.type == Tok::Ident || prev.type == Tok::Keyword || prev.type == Tok::Op) {
        for (unsigned char ch : prev.text) if ((ch & 0xC0) != 0x80) col++;
    } else col++;
    throw SyntaxError("brak ';' na końcu instrukcji (dalej: " + tokDesc(peek()) + ")", file, prev.line, col);
}

// ======================================================================= instrukcje
// record Punkt(x: f64, y: f64 = 0.0) { ...metody... }  albo  record Punkt(x: f64, y: f64);
// Przepisywane na poziomie tokenów na: struct Punkt { readonly x: f64; readonly y: f64 = 0.0; ...metody... }
void Parser::rewriteRecord(size_t start) {
    size_t q = start + 1;                     // nazwa
    size_t paren = q + 1;
    if (t[paren].type == Tok::Op && (t[paren].text == "<" || t[paren].text == "[")) {   // parametry typu
        int depth = 0;
        for (; paren < t.size(); paren++) {
            const std::string& x = t[paren].text;
            if (t[paren].type != Tok::Op) continue;
            if (x == "<" || x == "[") depth++;
            else if (x == ">" || x == "]") depth--;
            else if (x == ">>") depth -= 2;
            if (depth <= 0) { paren++; break; }
        }
    }
    if (paren >= t.size() || t[paren].type != Tok::Op || t[paren].text != "(") failAt(t[start], "oczekiwano '(' z listą pól rekordu");
    std::vector<std::vector<Token>> fields(1);
    size_t i = paren + 1;
    int depth = 0;
    for (; i < t.size(); i++) {
        const Token& x = t[i];
        if (x.type == Tok::End) failAt(t[paren], "niezamknięta lista pól rekordu");
        if (x.type == Tok::Op && (x.text == "(" || x.text == "[" || x.text == "{")) depth++;
        if (x.type == Tok::Op && (x.text == ")" || x.text == "]" || x.text == "}")) {
            if (depth == 0) break;
            depth--;
        }
        if (depth == 0 && x.type == Tok::Op && x.text == ",") { fields.emplace_back(); continue; }
        fields.back().push_back(x);
    }
    if (fields.back().empty()) fields.pop_back();
    size_t after = i + 1;                     // za ')'
    std::vector<Token> out;
    Token kw = t[start];
    kw.type = Tok::Keyword; kw.text = "struct";
    out.push_back(kw);
    for (size_t k = q; k < paren; k++) out.push_back(t[k]);
    Token br = t[paren]; br.type = Tok::Op; br.text = "{";
    out.push_back(br);
    for (auto& f : fields) {
        if (f.empty() || f[0].type != Tok::Ident) failAt(f.empty() ? t[paren] : f[0], "pole rekordu: oczekiwano 'nazwa: typ'");
        Token ro = f[0]; ro.type = Tok::Ident; ro.text = "readonly";
        out.push_back(ro);
        for (auto& x : f) out.push_back(x);
        Token sc = f.back(); sc.type = Tok::Op; sc.text = ";";
        out.push_back(sc);
    }
    size_t restFrom;
    if (after < t.size() && t[after].type == Tok::Op && t[after].text == "{") restFrom = after + 1;   // ciało: zamyka je '}'
    else {
        Token cl = t[i]; cl.type = Tok::Op; cl.text = "}";
        out.push_back(cl);
        restFrom = after;
        if (restFrom < t.size() && t[restFrom].type == Tok::Op && t[restFrom].text == ";") restFrom++;
    }
    std::vector<Token> nt(t.begin(), t.begin() + (std::ptrdiff_t)start);
    nt.insert(nt.end(), out.begin(), out.end());
    nt.insert(nt.end(), t.begin() + (std::ptrdiff_t)restFrom, t.end());
    t.swap(nt);
}

void Parser::rewriteRecords() {
    for (size_t i = 0; i + 2 < t.size(); i++) {
        if (t[i].type != Tok::Ident || t[i].text != "record" || t[i + 1].type != Tok::Ident || t[i + 2].type != Tok::Op) continue;
        const std::string& o = t[i + 2].text;
        if (o != "(" && o != "<" && o != "[") continue;
        if (i > 0) {
            const Token& pv = t[i - 1];
            bool stmtStart = pv.type == Tok::Newline || (pv.type == Tok::Op && (pv.text == ";" || pv.text == "{" || pv.text == "}"));
            if (!stmtStart) continue;
        }
        rewriteRecord(i);
    }
}

Node* Parser::parseStatement() {
    const Token& tk = peek();
    if (tk.type == Tok::Op) {
        if (tk.text == "@") {
            std::vector<Node*> decs;
            while (acceptOp("@")) {
                Node* d;
                if (isKw("parallel")) {          // @parallel — dyrektywa (słowo kluczowe)
                    const Token& pt = next();
                    Node* nm = mk(NK::Name, pt);
                    nm->name = intern("parallel_fn");
                    d = nm;
                    if (isOp("(")) { const Token& ct = next(); d = parseCallArgs(d, ct); }
                } else d = parsePostfix();
                // @layout(c), @export(C): gołe identyfikatory w dyrektywach traktujemy jak teksty
                if (d->k == NK::Call && d->a->k == NK::Name) {
                    static const std::unordered_set<std::string> directives = {"layout", "export", "jit", "aot", "align", "parallel_fn", "cuda"};
                    if (directives.count(nameOf(d->a->name))) {
                        for (Node* arg : d->list) {
                            if (arg->k == NK::ArgPos && arg->a->k == NK::Name) {
                                Node* s = new Node(NK::Str, arg->a->line, arg->a->col);
                                s->s = nameOf(arg->a->name);
                                arg->a = s;
                            }
                        }
                    }
                }
                decs.push_back(d);
                skipNL();
            }
            acceptKw("pub");
            bool isAsync = acceptKw("async");
            if (isFuncKw()) return parseFuncDef(decs, isAsync);
            if (isAsync && (isKw("for") || isKw("with"))) return parseStatement();
            if (isAsync) fail("oczekiwano 'fun', 'met', 'for' lub 'with' po 'async'");
            if (acceptKw("class")) return parseClassDef(decs, ClassKind::Class);
            if (acceptKw("struct")) return parseClassDef(decs, ClassKind::Struct);
            if (acceptKw("interface")) return parseClassDef(decs, ClassKind::Interface);
            if (acceptKw("enum")) return parseEnumDef(decs);
            if (acceptKw("unsafe") && isFuncKw()) return parseFuncDef(decs, false);
            if (classBody && (peek().type == Tok::Ident || isKw("const"))) {   // @Atrybut przed polem / właściwością
                Node* n = parseStatement();
                if (n && (n->k == NK::Decl || n->k == NK::PropDef)) { n->list2 = decs; return n; }
                fail("atrybut (@...) w ciele klasy musi poprzedzać pole, właściwość albo metodę");
            }
            fail("dekorator musi poprzedzać fun, met, con, class, struct, interface lub enum");
        }
        if (tk.text == "{") return parseBlock(true);
    }
    if (tk.type == Tok::Keyword) {
        const std::string& k = tk.text;
        if (k == "if") { next(); return parseIf(); }
        if (k == "while") { next(); return parseWhile(-1); }
        if (k == "for") { next(); return parseFor(-1, false); }
        if (k == "parallel" && isKw("for", 1)) { next(); next(); return parseFor(-1, true); }
        if (k == "try") { next(); return parseTry(); }
        if (k == "with") { next(); return parseWith(); }
        if (k == "match") { next(); return parseMatch(false); }
        if (k == "fun" || k == "met" || k == "con" || k == "def") return parseFuncDef({}, false);
        if (k == "async") {
            next();
            if (isFuncKw()) return parseFuncDef({}, true);
            if (acceptKw("for")) return parseFor(-1, false);
            if (acceptKw("with")) return parseWith();
            fail("oczekiwano 'fun', 'met', 'for' lub 'with' po 'async'");
        }
        if (k == "unsafe") {
            next();
            if (isFuncKw()) return parseFuncDef({}, false);
            return parseBlock(true);
        }
        if (k == "pub") { next(); return parseStatement(); }
        if (k == "class") { next(); return parseClassDef({}, ClassKind::Class); }
        if (k == "struct") { next(); return parseClassDef({}, ClassKind::Struct); }
        if (k == "interface") { next(); return parseClassDef({}, ClassKind::Interface); }
        if (k == "enum") { next(); return parseEnumDef({}); }
        if (k == "extern") { next(); return parseExtern(); }
        if (k == "import") { Node* n = parseImport(); endSimpleStatement(); return n; }
        if (k == "from" && !(peek(1).type == Tok::Ident && (isKw("in", 2) || isOp(":", 2)))) {
            Node* n = parseFromImport(); endSimpleStatement(); return n;
        }
    }
    if (classBody && tk.type == Tok::Ident) {
        static const std::unordered_set<std::string> mods = {"private", "protected", "public", "static", "readonly"};
        if (mods.count(tk.text) && (peek(1).type == Tok::Ident || peek(1).type == Tok::Keyword)) return parseMember();
        if (tk.text == "prop" && peek(1).type == Tok::Ident) { next(); return parseProp(tk); }
    }
    // test "nazwa" { ... } — blok testu uruchamiany tylko przez `axiom test`
    // test "nazwa" (a: int, b: int in 1 to 9) where a != b { ... } — test własności dla losowych danych
    if (tk.type == Tok::Ident && tk.text == "test" && peek(1).type == Tok::String && (isOp("{", 2) || isOp("(", 2))) {
        next();
        Node* n = mk(NK::Test, tk);
        n->s = next().text;
        if (acceptOp("(")) {
            n->fn = new FuncDecl();
            n->fn->name = "test";
            n->fn->line = tk.line;
            n->fn->needs = NEED_ALL;
            while (!isOp(")")) {
                Param pr;
                pr.line = peek().line; pr.col = peek().col;
                pr.mode = ParamMode::Move;
                pr.name = expectIdent("nazwa danej losowej");
                if (acceptOp(":")) pr.type = parseType();
                if (acceptKw("in")) pr.deflt = parseExpr();      // zbiór wartości do losowania
                if (!pr.type && !pr.deflt) fail("dana losowa wymaga typu lub zbioru: nazwa: typ albo nazwa in zbiór");
                n->fn->params.push_back(pr);
                if (!acceptOp(",")) break;
            }
            expectOp(")", "zamykające dane testu");
            if (isId("where")) { next(); n->b = parseCond(); }
        }
        n->a = parseBlock(true);
        return n;
    }
    if (tk.type == Tok::Ident && isOp(":", 1)) {
        if (isKw("for", 2) || isKw("while", 2) || (isKw("parallel", 2) && isKw("for", 3))) {
            int label = intern(next().text);
            next();
            if (acceptKw("while")) return parseWhile(label);
            bool par = acceptKw("parallel");
            expectKw("for");
            return parseFor(label, par);
        }
    }
    Node* n = parseSimple();
    endSimpleStatement();
    return n;
}

Node* Parser::parseSimple() {
    const Token& tk = peek();
    if (tk.type == Tok::Ident && tk.text == "del" && (peek(1).type == Tok::Ident || isKw("this", 1))) {
        // del x[i];  del x[a:b];  del obiekt.pole;  -> wywołania funkcji wbudowanych
        next();
        Node* blk = mk(NK::Block, tk);
        for (;;) {
            Node* target = parseExpr();
            Node* call = mk(NK::Call, tk);
            auto name = [&](const char* n) { Node* x = mk(NK::Name, tk); x->name = intern(n); return x; };
            auto arg = [&](Node* e) { Node* x = mk(NK::ArgPos, tk); x->a = e ? e : mk(NK::None, tk); call->list.push_back(x); };
            if (target->k == NK::Index && target->list.size() == 1 && target->list[0]->k == NK::Slice && !target->list[0]->c) {
                call->a = name("__delslice__");
                arg(target->a); arg(target->list[0]->a); arg(target->list[0]->b);
            } else if (target->k == NK::Index && target->list.size() == 1 && target->list[0]->k != NK::Slice) {
                call->a = name("__delitem__");
                arg(target->a); arg(target->list[0]);
            } else if (target->k == NK::Attr) {
                call->a = name("delattr");
                Node* s = mk(NK::Str, tk);
                s->s = nameOf(target->name);
                arg(target->a); arg(s);
            } else failAt(tk, "del obsługuje elementy (del x[i], del x[a:b]) i atrybuty (del obiekt.pole)");
            Node* st = mk(NK::ExprStmt, tk);
            st->a = call;
            blk->list.push_back(st);
            if (!acceptOp(",")) break;
        }
        if (blk->list.size() == 1) return blk->list[0];
        return blk;
    }
    if (tk.type == Tok::Keyword) {
        const std::string& k = tk.text;
        if (k == "pass") { next(); return mk(NK::Pass, tk); }
        if (k == "break" || k == "continue") {
            next();
            Node* n = mk(k == "break" ? NK::Break : NK::Continue, tk);
            if (peek().type == Tok::Ident) n->name = intern(next().text);
            return n;
        }
        if (k == "return") {
            next();
            Node* n = mk(NK::Return, tk);
            if (!isNL() && !isOp(";") && !isOp("}") && peek().type != Tok::End) n->a = parseExprList(true);
            return n;
        }
        if (k == "raise") {
            next();
            Node* n = mk(NK::Raise, tk);
            if (!isNL() && !isOp(";") && !isOp("}") && peek().type != Tok::End) {
                n->a = parseExpr();
                if (acceptKw("from")) n->b = parseExpr();
            }
            return n;
        }
        if (k == "global" || k == "nonlocal") {
            next();
            Node* n = mk(k == "global" ? NK::Global : NK::Nonlocal, tk);
            do { n->names.push_back(expectIdent()); } while (acceptOp(","));
            if (!funcs.empty()) {
                for (int nm : n->names) (k == "global" ? funcs.back()->globals : funcs.back()->nonlocals).insert(nm);
            } else if (k == "nonlocal") failAt(tk, "'nonlocal' poza funkcją");
            return n;
        }
        if (k == "defer") {
            next();
            Node* n = mk(NK::Defer, tk);
            if (isOp("{")) { Node* d = mk(NK::DoBlock, tk); d->a = parseBlock(true); n->a = d; }
            else n->a = parseExpr();
            return n;
        }
        if (k == "const") {
            next();
            Node* n = mk(NK::Decl, tk);
            n->flag = true;
            n->name = expectIdent("nazwa stałej");
            if (acceptOp(":")) n->type = parseType();
            expectOp("=", "w deklaracji stałej");
            n->a = parseExpr();
            return n;
        }
    }
    if (tk.type == Tok::Ident && tk.text == "type" && peek(1).type == Tok::Ident && (isOp("=", 2) || isOp("[", 2))) {
        next();
        Node* n = mk(NK::TypeAliasDef, tk);
        n->name = expectIdent();
        if (isOp("[")) skipTypeParams();
        expectOp("=");
        n->type = parseType();
        return n;
    }
    if (tk.type == Tok::Ident && isOp(":", 1)) return parseDecl();

    Node* lhs = parseExprList(true);
    if (isOp("=") || (isOp("+=") || isOp("-=")) ) {
        static const int thisId = intern("this");
        if (tk.type == Tok::Keyword && tk.text == "this" && lhs->k == NK::Name && lhs->name == thisId)
            failAt(tk, "nie można przypisać wartości do 'this'");
    }
    if (isOp("=")) {
        Node* n = mk(NK::Assign, tk);
        n->list.push_back(lhs);
        Node* rhs = nullptr;
        while (acceptOp("=")) {
            rhs = parseExprList(true);
            if (isOp("=")) n->list.push_back(rhs);
        }
        n->a = rhs;
        return n;
    }
    static const std::pair<const char*, int> aug[] = {
        {"+=", OP_ADD}, {"-=", OP_SUB}, {"*=", OP_MUL}, {"/=", OP_DIV}, {"//=", OP_FLOORDIV},
        {"%=", OP_MOD}, {"**=", OP_POW}, {"^=", OP_POW}, {"@=", OP_MATMUL}, {"&=", OP_BAND}, {"|=", OP_BOR},
        {"<<=", OP_SHL}, {">>=", OP_SHR}
    };
    for (auto& a : aug) {
        if (isOp(a.first)) {
            next();
            Node* n = mk(NK::AugAssign, tk);
            n->op = a.second;
            n->a = lhs;
            n->b = parseExpr();
            return n;
        }
    }
    Node* n = mk(NK::ExprStmt, tk);
    n->a = lhs;
    return n;
}

Node* Parser::parseDecl() {
    const Token& tk = peek();
    Node* n = mk(NK::Decl, tk);
    n->name = expectIdent();
    expectOp(":");
    n->type = parseType();
    if (acceptOp("=")) n->a = parseExprList(false);
    return n;
}

Node* Parser::parseCond() {
    bool saved = noBrace;
    noBrace = true;
    Node* e = parseExpr();
    noBrace = saved;
    return e;
}

Node* Parser::parseIf() {
    Node* n = mk(NK::If, t[p - 1]);
    n->list.push_back(parseCond());
    n->list2.push_back(parseBlock());
    while (kwAfterNL("elif")) {
        next();
        n->list.push_back(parseCond());
        n->list2.push_back(parseBlock());
    }
    if (kwAfterNL("else")) {
        next();
        if (acceptKw("if")) {   // `else if` jako synonim `elif`
            Node* inner = parseIf();
            Node* blk = new Node(NK::Block, inner->line, inner->col);
            blk->flag = true;
            blk->list.push_back(inner);
            n->c = blk;
        } else n->c = parseBlock();
    }
    return n;
}

Node* Parser::parseWhile(int label) {
    Node* n = mk(NK::While, t[p - 1]);
    n->name = label;
    n->a = parseCond();
    n->b = parseBlock();
    if (kwAfterNL("else")) { next(); n->c = parseBlock(); }
    return n;
}

Node* Parser::parseTargetList() {
    const Token& tk = peek();
    std::vector<Node*> items;
    bool trailing = false;
    for (;;) {
        if (isOp("*")) {
            const Token& st = next();
            Node* s = mk(NK::Starred, st);
            s->a = parseBitOr();
            items.push_back(s);
        } else items.push_back(parseBitOr());
        if (!acceptOp(",")) break;
        trailing = true;
        if (isKw("in") || isOp("=")) break;
        trailing = false;
    }
    if (items.size() == 1 && !trailing && items[0]->k != NK::Starred) return items[0];
    Node* tup = mk(NK::Tuple, tk);
    tup->list = items;
    return tup;
}

Node* Parser::parseFor(int label, bool parallel) {
    Node* n = mk(NK::For, t[p - 1]);
    n->name = label;
    n->flag = parallel;
    n->a = parseTargetList();
    expectKw("in");
    n->b = parseCond();
    if (isId("reduce") && isOp("(", 1)) {          // reduce(+: suma, licznik) — operator i zmienne redukcji
        next(); next();
        if (peek().type == Tok::End || isOp(")")) fail("niezamknięte reduce(...)");
        n->s = next().text;                        // + * min max & | xor and or
        expectOp(":", "w reduce(operator: zmienne)");
        do { n->names.push_back(expectIdent("zmienna redukcji")); } while (acceptOp(","));
        if (!isOp(")")) fail("niezamknięte reduce(...)");
        next();
    }
    n->c = parseBlock();
    if (kwAfterNL("else")) { next(); n->d = parseBlock(); }
    return n;
}

Node* Parser::parseTry() {
    Node* n = mk(NK::Try, t[p - 1]);
    n->a = parseBlock();
    while (kwAfterNL("except")) {
        const Token& tk = next();
        Node* h = mk(NK::Except, tk);
        h->flag = acceptOp("*");
        if (!isOp("{")) {
            bool saved = noBrace; noBrace = true;
            h->a = parseExpr();
            noBrace = saved;
            if (acceptKw("as")) h->name = expectIdent();
        }
        h->b = parseBlock();
        n->list.push_back(h);
    }
    if (kwAfterNL("else")) { next(); n->b = parseBlock(); }
    if (kwAfterNL("finally")) { next(); n->c = parseBlock(); }
    if (n->list.empty() && !n->c) fail("'try' wymaga co najmniej jednego 'except' lub 'finally'");
    return n;
}

Node* Parser::parseWith() {
    Node* n = mk(NK::With, t[p - 1]);
    do {
        Node* it = mk(NK::WithItem);
        it->a = parseCond();
        if (acceptKw("as")) it->b = parseBitOr();
        n->list.push_back(it);
    } while (acceptOp(","));
    n->c = parseBlock();
    return n;
}

Node* Parser::parseMatch(bool asExpr) {
    Node* n = mk(asExpr ? NK::MatchExpr : NK::Match, t[p - 1]);
    n->a = parseCond();
    skipNL();
    expectOp("{", "po wyrażeniu match");
    bool saved = noBrace; noBrace = false;
    for (;;) {
        while (isNL() || isOp(";") || isOp(",")) next();
        if (acceptOp("}")) break;
        const Token& tk = peek();
        if (!acceptKw("case")) fail("oczekiwano 'case' w bloku match");
        Node* c = mk(NK::Case, tk);
        c->a = parsePattern();
        if (acceptKw("if")) c->b = parseOr();
        expectOp("=>", "po wzorcu case");
        if (isOp("{")) { c->c = parseBlock(true); c->flag = true; }
        else if (isKw("raise") || isKw("return") || isKw("break") || isKw("continue") || isKw("pass")) {
            // case x => raise Błąd(...)  — pojedyncza instrukcja sterująca
            Node* blk = mk(NK::Block);
            blk->flag = true;
            blk->list.push_back(parseSimple());
            c->c = blk;
            c->flag = true;
        } else c->c = parseExpr();
        n->list.push_back(c);
    }
    noBrace = saved;
    return n;
}

void Parser::skipTypeParams() {
    expectOp("[");
    int depth = 1;
    while (depth > 0) {
        if (peek().type == Tok::End) fail("niezamknięta lista parametrów typu");
        if (isOp("[")) depth++;
        else if (isOp("]")) depth--;
        next();
    }
}

// <T, U: Ograniczenie>  (styl C#)  lub  [T, U]  (zapis zgodny wstecz)
void Parser::parseTypeParams(std::vector<int>& names, std::vector<TypeNode*>& constraints) {
    bool angle = isOp("<");
    next();
    const char* close = angle ? ">" : "]";
    while (!isOp(close) && !(angle && isOp(">>"))) {
        int nm = expectIdent("nazwa parametru typu");
        for (int other : names) if (other == nm) fail("parametr typu '" + nameOf(nm) + "' występuje dwukrotnie");
        names.push_back(nm);
        constraints.push_back(acceptOp(":") ? parseConstraint() : nullptr);
        if (!acceptOp(",")) break;
    }
    if (names.empty()) fail("pusta lista parametrów typu");
    if (angle) expectCloseAngle(); else expectOp("]", "zamykające parametry typu");
}

// Ograniczenie parametru typu: jeden typ albo kilka naraz (T: Porownywalny + Drukowalny).
TypeNode* Parser::parseConstraint() {
    TypeNode* first = parseType();
    if (!isOp("+")) return first;
    auto* all = new TypeNode();
    all->name = "&";
    all->args.push_back(first);
    while (acceptOp("+")) all->args.push_back(parseType());
    return all;
}

// Klauzula where (jak w C#): fun f<T, U>(...) where T: A + B, U: C { ... }
void Parser::parseWhere(std::vector<int>& names, std::vector<TypeNode*>& constraints) {
    next();   // where
    do {
        skipNL();
        int nm = expectIdent("nazwa parametru typu");
        size_t idx = names.size();
        for (size_t i = 0; i < names.size(); i++) if (names[i] == nm) idx = i;
        if (idx == names.size()) fail("klauzula where: '" + nameOf(nm) + "' nie jest parametrem typu");
        expectOp(":", "w klauzuli where");
        TypeNode* c = parseConstraint();
        if (constraints[idx]) {
            auto* all = new TypeNode();
            all->name = "&";
            for (TypeNode* x : {constraints[idx], c}) {
                if (x->name == "&") for (auto* a : x->args) all->args.push_back(a);
                else all->args.push_back(x);
            }
            c = all;
        }
        constraints[idx] = c;
    } while (acceptOp(","));
    skipNL();
}

// ---------------------------------------------------------------- składowe klasy z modyfikatorami
// private / protected / public / static / readonly przed polem, metodą, funkcją lub właściwością.
Node* Parser::parseMember() {
    const Token& tk = peek();
    int access = 0;
    bool isStatic = false, readonly = false;
    for (;;) {
        const Token& m = peek();
        if (m.type != Tok::Ident) break;
        if (m.text == "private") access = 2;
        else if (m.text == "protected") access = 1;
        else if (m.text == "public") access = 0;
        else if (m.text == "static") isStatic = true;
        else if (m.text == "readonly") readonly = true;
        else break;
        next();
    }
    Node* n = parseStatement();
    switch (n->k) {
        case NK::FuncDef:
            if (isStatic && n->fn->isMethod) failAt(tk, "metoda statyczna to 'fun' w ciele klasy (bez 'static met')");
            if (readonly) failAt(tk, "'readonly' dotyczy tylko pól");
            n->fn->access = access;
            break;
        case NK::Decl:
            if (n->flag && readonly) failAt(tk, "'const' jest już tylko do odczytu");
            n->op = access;
            n->flag2 = isStatic;
            n->ival = readonly ? 1 : 0;
            break;
        case NK::Assign:   // static licznik = 0;
            if (n->list.size() == 1 && n->list[0]->k == NK::Name && (isStatic || access || readonly)) {
                Node* d = new Node(NK::Decl, n->line, n->col);
                d->name = n->list[0]->name;
                d->a = n->a;
                d->op = access;
                d->flag2 = isStatic;
                d->ival = readonly ? 1 : 0;
                return d;
            }
            failAt(tk, "modyfikator wymaga deklaracji pola, metody lub właściwości");
        case NK::PropDef:
            if (isStatic) failAt(tk, "właściwości statyczne nie są jeszcze obsługiwane");
            n->op = access;
            break;
        default:
            failAt(tk, "modyfikator wymaga deklaracji pola, metody lub właściwości");
    }
    return n;
}

Node* Parser::makeAccessor(const Token& tk, const std::string& name, TypeNode* type, bool setter, const FuncDecl* needs) {
    Node* f = mk(NK::FuncDef, tk);
    FuncDecl* fd = new FuncDecl();
    fd->line = tk.line;
    fd->name = (setter ? "set_" : "get_") + name;
    fd->nameId = intern(fd->name);
    fd->isMethod = true;
    Param self; self.name = intern("this");
    fd->params.push_back(self);
    if (setter) { Param v; v.name = intern("value"); v.type = type; v.mode = ParamMode::Move; fd->params.push_back(v); }
    else fd->ret = type;
    fd->needs = needs->needs; fd->hasNeeds = needs->hasNeeds; fd->needsLine = needs->needsLine; fd->needsCol = needs->needsCol;
    f->fn = fd;
    funcs.push_back(fd);
    bool savedCB = classBody; classBody = false;
    bool savedNB = noBrace; noBrace = false;
    if (acceptOp("=>")) {
        fd->exprBody = true;
        fd->body = parseExpr();
        endSimpleStatement();
    } else {
        fd->body = parseBlock(false);
    }
    noBrace = savedNB;
    classBody = savedCB;
    funcs.pop_back();
    return f;
}

// prop nazwa: T => wyrażenie;                         (tylko get)
// prop nazwa: T { get { ... } set { ... value ... } }   (pełna)
// prop nazwa: T { get; set; } [= początkowa];           (automatyczna; bez set: tylko do odczytu poza con)
Node* Parser::parseProp(const Token& tk) {
    Node* n = mk(NK::PropDef, tk);
    n->name = expectIdent("nazwa właściwości");
    if (acceptOp(":")) n->type = parseType();
    const std::string nm = nameOf(n->name);
    FuncDecl clause;                     // wspólna klauzula needs obu akcesorów
    parseNeeds(&clause);
    if (isOp("=>")) {
        n->a = makeAccessor(tk, nm, n->type, false, &clause);
        return n;
    }
    skipNL();
    expectOp("{", "po nazwie właściwości");
    bool autoGet = false, autoSet = false;
    for (;;) {
        while (isNL() || isOp(";")) next();
        if (acceptOp("}")) break;
        int access = 0;
        if (isId("private")) { next(); access = 2; }
        else if (isId("protected")) { next(); access = 1; }
        const Token& at = peek();
        if (isId("get")) {
            next();
            if (n->a || autoGet) fail("właściwość ma już 'get'");
            if (isOp(";") || isOp("}")) { autoGet = true; acceptOp(";"); continue; }
            n->a = makeAccessor(at, nm, n->type, false, &clause);
        } else if (isId("set") || isId("init")) {
            next();
            if (n->b || autoSet) fail("właściwość ma już 'set'");
            n->ival = access;
            if (isOp(";") || isOp("}")) { autoSet = true; acceptOp(";"); n->names.push_back(access); continue; }
            n->b = makeAccessor(at, nm, n->type, true, &clause);
        } else fail("oczekiwano 'get' lub 'set' we właściwości, napotkano " + tokDesc(peek()));
        n->names.push_back(access);
    }
    if (autoGet || autoSet) {
        if (n->a || n->b) fail("właściwość automatyczna ({ get; set; }) nie może mieć ciała akcesora");
        if (!autoGet) fail("właściwość automatyczna wymaga 'get;'");
        n->flag = true;            // automatyczna = pole
        n->flag2 = !autoSet;       // tylko do odczytu
        if (acceptOp("=")) { n->c = parseExpr(); endSimpleStatement(); }
    } else if (!n->a) fail("właściwość wymaga 'get'");
    return n;
}

// ---------------------------------------------------------------- lambdy w stylu C#: x => ..., (a, b) => ...
bool Parser::shortLambdaAhead() const {
    if (peek().type == Tok::Ident && isOp("=>", 1)) return true;
    if (!isOp("(")) return false;
    int depth = 0;
    for (size_t k = 0;; k++) {
        const Token& x = peek(k);
        if (x.type == Tok::End) return false;
        if (x.type == Tok::Op) {
            if (x.text == "(" || x.text == "[" || x.text == "{") depth++;
            else if (x.text == ")" || x.text == "]" || x.text == "}") {
                if (--depth == 0) return isOp("=>", k + 1);
            }
        }
    }
}

Node* Parser::parseShortLambda() {
    const Token& tk = peek();
    Node* n = mk(NK::Lambda, tk);
    FuncDecl* fd = new FuncDecl();
    fd->name = "<lambda>";
    fd->nameId = intern(fd->name);
    fd->line = tk.line;
    if (acceptOp("(")) parseParams(fd, ")");
    else { Param pr; pr.name = expectIdent("parametr lambdy"); fd->params.push_back(pr); }
    expectOp("=>");
    fd->needs = lambdaNeeds();
    n->fn = fd;
    funcs.push_back(fd);
    bool saved = noBrace; noBrace = false;
    if (isOp("{")) {   // x => { instrukcje } (jak w C#)
        bool savedCB = classBody; classBody = false;
        fd->body = parseBlock(false);
        classBody = savedCB;
    } else {
        fd->exprBody = true;
        fd->body = parseExpr();
    }
    noBrace = saved;
    funcs.pop_back();
    return n;
}

void Parser::parseParams(FuncDecl* fd, const char* close) {
    bool kwOnly = false;
    while (!isOp(close)) {
        Param pr;
        if (acceptOp("/")) {
            for (auto& q : fd->params) q.posOnly = true;
            if (!acceptOp(",")) break;
            continue;
        }
        if (acceptOp("**")) {
            pr.kind = ParamKind::DStar;
            pr.name = expectIdent("nazwa parametru");
            if (acceptOp(":")) pr.type = parseType();
        } else if (acceptOp("*")) {
            if (isOp(",") || isOp(close)) { kwOnly = true; if (!acceptOp(",")) break; continue; }
            pr.kind = ParamKind::Star;
            pr.name = expectIdent("nazwa parametru");
            if (acceptOp(":")) pr.type = parseType();
            kwOnly = true;
        } else {
            if ((isId("mut") || isId("move")) && peek(1).type == Tok::Ident)
                pr.mode = next().text == "mut" ? ParamMode::Mut : ParamMode::Move;
            pr.line = peek().line; pr.col = peek().col;
            if (isKw("this")) fail("'this' jest dostępne w metodzie automatycznie — nie deklaruj go jako parametru");
            pr.name = expectIdent("nazwa parametru");
            if (acceptOp(":")) pr.type = parseType();
            if (acceptOp("=")) pr.deflt = parseExpr();
            pr.kwOnly = kwOnly;
        }
        fd->params.push_back(pr);
        if (!acceptOp(",")) break;
    }
    expectOp(close);
}

// needs net, db — zależności funkcji od świata zewnętrznego
void Parser::parseNeeds(FuncDecl* fd) {
    fd->needsLine = peek().line; fd->needsCol = peek().col;
    if (!isId("needs")) return;
    next();
    fd->hasNeeds = true;
    fd->needsLine = peek().line; fd->needsCol = peek().col;
    do {
        const Token& nt = peek();
        uint8_t m = nt.type == Tok::Ident ? needByName(nt.text) : 0;
        if (!m) fail("nieznana zależność w needs: " + tokDesc(nt) + " (dostępne: " + needNames(0x3F) + ")");
        fd->needs |= m;
        next();
    } while (acceptOp(","));
}

// fun nazwa(...) { }        fun(T) nazwa(...) { }      — funkcja (w klasie: statyczna)
// met nazwa(...) { }        met(T) nazwa(...) { }      — metoda, niejawne `this`
// con(...) { }                                         — konstruktor, niejawne `this`
Node* Parser::parseFuncDef(std::vector<Node*> decorators, bool isAsync) {
    const Token& tk = next();   // fun / met / con
    const std::string kw = tk.text;
    if (kw == "def")
        failAt(tk, "słowo 'def' nie istnieje w Axiom — użyj 'fun' (funkcja), 'met' (metoda) lub 'con' (konstruktor)");
    bool isMet = kw == "met", isCon = kw == "con";
    if ((isMet || isCon) && !classBody)
        failAt(tk, "'" + kw + "' może wystąpić tylko w ciele class, struct, interface lub enum — poza klasą użyj 'fun'");
    if (isCon && isAsync) failAt(tk, "konstruktor 'con' nie może być 'async'");
    Node* n = mk(NK::FuncDef, tk);
    FuncDecl* fd = new FuncDecl();
    fd->line = tk.line;
    fd->isAsync = isAsync;
    fd->decorators = std::move(decorators);
    fd->isMethod = isMet || isCon;   // (także fun Typ.nazwa — niżej)
    fd->isCtor = isCon;
    if (isCon) {
        fd->name = "con";
        fd->nameId = intern("__init__");
        if (peek().type == Tok::Ident)
            fail("konstruktor nie ma nazwy ani typu zwracanego — zapis: con(parametry) { ... }");
        expectOp("(", "po 'con'");
    } else {
        if (acceptOp("(")) {    // typ zwracany: fun(i32) nazwa(...)
            if (isOp(")")) fail("pusty typ zwracany — pomiń nawias albo podaj typ, np. '" + kw + "(i32) nazwa()'");
            fd->ret = parseType();
            expectOp(")", "zamykające typ zwracany");
        }
        if (peek().type != Tok::Ident) fail(isMet ? "oczekiwano nazwy metody" : "oczekiwano nazwy funkcji");
        fd->name = next().text;
        if (!isMet && isOp(".") && peek(1).type == Tok::Ident) {   // fun str.krzycz() — metoda rozszerzająca
            next();
            fd->extendType = fd->name;
            fd->name = next().text;
            fd->isMethod = true;
        }
        fd->nameId = intern(fd->name);
        if (isOp("[") || isOp("<")) parseTypeParams(fd->typeParams, fd->typeConstraints);
        expectOp("(", isMet ? "po nazwie metody" : "po nazwie funkcji");
    }
    static const int thisId = intern("this"), selfId = intern("self");
    if (fd->isMethod || !fd->extendType.empty()) { Param pr; pr.name = thisId; fd->params.push_back(pr); }
    parseParams(fd, ")");
    if (fd->isMethod && fd->params.size() > 1 && fd->params[1].name == selfId)
        failAt(tk, "metoda nie deklaruje 'self' — obiekt jest dostępny automatycznie jako 'this'");
    if (isOp("->"))
        fail("typ zwracany podaje się w nawiasie po słowie kluczowym, np. '" + (isCon ? std::string("met") : kw) + "(i32) nazwa()'");
    if (isId("where")) {
        if (fd->typeParams.empty()) fail("klauzula where wymaga parametrów typu (fun f<T>(...) where T: ...)");
        parseWhere(fd->typeParams, fd->typeConstraints);
    }
    parseNeeds(fd);
    n->fn = fd;
    if ((allowNoBody || inExtern) && !isOp("{")) {
        fd->noBody = true;
        fd->isExtern = inExtern;
        endSimpleStatement();
        return n;
    }
    funcs.push_back(fd);
    bool savedCB = classBody; classBody = false;
    fd->body = parseBlock(false);
    classBody = savedCB;
    funcs.pop_back();
    return n;
}

Node* Parser::parseClassDef(std::vector<Node*> decorators, ClassKind kind) {
    const Token& tk = t[p - 1];
    Node* n = mk(NK::ClassDef, tk);
    ClassDecl* cd = new ClassDecl();
    cd->kind = kind;
    cd->line = tk.line;
    cd->decorators = std::move(decorators);
    if (peek().type != Tok::Ident) fail("oczekiwano nazwy typu");
    cd->name = next().text;
    cd->nameId = intern(cd->name);
    if (isOp("[") || isOp("<")) parseTypeParams(cd->typeParams, cd->typeConstraints);
    if (acceptOp("(")) {
        while (!isOp(")")) {
            cd->bases.push_back(parseExpr());
            if (!acceptOp(",")) break;
        }
        expectOp(")");
    }
    if (isId("where")) {
        if (cd->typeParams.empty()) fail("klauzula where wymaga parametrów typu (class Box<T> where T: ...)");
        parseWhere(cd->typeParams, cd->typeConstraints);
    }
    if (kind == ClassKind::Interface) allowNoBody++;
    std::vector<FuncDecl*> savedFuncs;
    savedFuncs.swap(funcs);
    bool savedCB = classBody; classBody = true;
    cd->body = parseBlock(false);
    classBody = savedCB;
    savedFuncs.swap(funcs);
    if (kind == ClassKind::Interface) allowNoBody--;
    n->cls = cd;
    return n;
}

Node* Parser::parseEnumDef(std::vector<Node*> decorators) {
    const Token& tk = t[p - 1];
    Node* n = mk(NK::ClassDef, tk);
    ClassDecl* cd = new ClassDecl();
    cd->kind = ClassKind::Enum;
    cd->line = tk.line;
    cd->decorators = std::move(decorators);
    if (peek().type != Tok::Ident) fail("oczekiwano nazwy enum");
    cd->name = next().text;
    cd->nameId = intern(cd->name);
    if (isOp("[") || isOp("<")) parseTypeParams(cd->typeParams, cd->typeConstraints);
    skipNL();
    expectOp("{", "po nazwie enum");
    Node* body = mk(NK::Block);
    std::vector<FuncDecl*> savedFuncs;
    savedFuncs.swap(funcs);
    bool savedCB = classBody; classBody = true;
    for (;;) {
        while (isNL() || isOp(",") || isOp(";")) next();
        if (acceptOp("}")) break;
        if (isFuncKw() || isKw("async") || isOp("@")) { body->list.push_back(parseStatement()); continue; }
        VariantDecl v;
        v.name = expectIdent("nazwa wariantu");
        if (acceptOp("(")) {
            while (!isOp(")")) {
                v.types.push_back(parseType());
                v.arity++;
                if (!acceptOp(",")) break;
            }
            expectOp(")");
        }
        if (acceptOp("=")) v.value = parseExpr();
        cd->variants.push_back(v);
    }
    classBody = savedCB;
    savedFuncs.swap(funcs);
    cd->body = body;
    n->cls = cd;
    return n;
}

Node* Parser::parseExtern() {
    const Token& tk = t[p - 1];
    if (peek().type != Tok::String) fail("oczekiwano konwencji wywołań, np. extern \"C\"");
    next();
    Node* blk = mk(NK::Block, tk);
    blk->flag = false;     // deklaracje trafiają do zasięgu otaczającego
    blk->flag2 = true;
    if (acceptKw("from")) {
        if (peek().type != Tok::String) fail("oczekiwano nazwy biblioteki");
        blk->s = next().text;
    }
    bool saved = inExtern;
    inExtern = true;
    Node* inner = parseBlock(false);
    inExtern = saved;
    blk->list = inner->list;
    for (Node* s : blk->list) if (s->k == NK::FuncDef && s->fn) s->fn->externLib = blk->s;
    return blk;
}

Node* Parser::parseImport() {
    const Token& tk = next();  // import
    Node* blk = nullptr;
    std::vector<Node*> items;
    if ((isId("c") || isId("py")) && peek(1).type == Tok::String) {
        Node* n = mk(NK::Import, tk);
        n->flag = true;
        std::string kind = next().text;          // c / py (kolejność obliczania jawnie)
        n->s = kind + ":" + next().text;
        expectKw("as");
        n->name = expectIdent();
        return n;
    }
    do {
        Node* n = mk(NK::Import, tk);
        std::string path;
        // nazwa modułu może być słowem kluczowym (import struct as st), ale wtedy wymagany jest alias
        bool kwName = peek().type == Tok::Keyword && (isKw("as", 1) || isOp(".", 1) || isOp(";", 1));
        const Token& nameTok = peek();
        path += kwName ? next().text : nameOf(expectIdent("nazwa modułu"));
        while (acceptOp(".")) path += "." + nameOf(expectIdent("nazwa modułu"));
        n->s = path;
        if (acceptKw("as")) n->name = expectIdent();
        else if (kwName) failAt(nameTok, "'" + path + "' jest słowem kluczowym — zaimportuj moduł pod inną nazwą: import " + path + " as nazwa");
        items.push_back(n);
    } while (acceptOp(","));
    if (items.size() == 1) return items[0];
    blk = mk(NK::Block, tk);
    blk->flag = false;
    blk->list = items;
    return blk;
}

Node* Parser::parseFromImport() {
    const Token& tk = next();  // from
    Node* n = mk(NK::ImportFrom, tk);
    int dots = 0;
    while (isOp(".") || isOp("..") || isOp("...")) dots += (int)next().text.size();
    std::string path;
    if (peek().type == Tok::Ident || (peek().type == Tok::Keyword && !isKw("import") && isKw("import", 1))) {
        path = next().text;
        while (acceptOp(".")) path += "." + nameOf(expectIdent());
    }
    n->ival = dots;
    n->s = path;
    expectKw("import");
    if (acceptOp("*")) { n->flag = true; return n; }
    bool paren = acceptOp("(");
    do {
        if (paren) skipNL();
        if (paren && isOp(")")) break;
        int nm = expectIdent("nazwa importowana");
        int alias = nm;
        if (acceptKw("as")) alias = expectIdent();
        n->names.push_back(nm);
        n->names.push_back(alias);
    } while (acceptOp(","));
    if (paren) { skipNL(); expectOp(")"); }
    return n;
}

// ======================================================================= typy
TypeNode* Parser::parseType() {
    TypeNode* first = parseOptType();
    if (!isOp("|")) return first;
    TypeNode* u = new TypeNode();
    u->name = "|";
    u->alts.push_back(first);
    while (acceptOp("|")) u->alts.push_back(parseOptType());
    return u;
}

TypeNode* Parser::parseOptType() {
    TypeNode* b = parseBaseType();
    while (isOp("?")) { next(); b->optional = true; }
    return b;
}

void Parser::expectCloseAngle() {
    if (isOp(">")) { next(); return; }
    if (isOp(">>")) { t[p].text = ">"; splitAngles.push_back(p); return; }
    if (isOp(">=") || isOp(">>=")) fail("oczekiwano '>' zamykającego argumenty typu");
    fail("oczekiwano '>' zamykającego argumenty typu");
}

TypeNode* Parser::parseBaseType() {
    TypeNode* tn = new TypeNode();
    const Token& tk = peek();
    if (tk.type == Tok::Op && tk.text == "?") { next(); tn->name = "?"; return tn; }
    if (tk.type == Tok::Int) { next(); tn->name = std::to_string(tk.ival); return tn; }
    if (tk.type == Tok::Keyword && tk.text == "none") { next(); tn->name = "none"; return tn; }
    if (acceptOp("(")) { TypeNode* in = parseType(); expectOp(")"); return in; }
    if (tk.type == Tok::Ident && tk.text == "fn" && isOp("(", 1)) {
        next(); next();
        tn->name = "fn";
        while (!isOp(")")) { tn->args.push_back(parseType()); if (!acceptOp(",")) break; }
        expectOp(")");
        if (acceptOp("->")) tn->args.push_back(parseType());
        return tn;
    }
    if (tk.type != Tok::Ident) fail("oczekiwano typu, napotkano " + tokDesc(tk));
    tn->name = next().text;
    while (isOp(".") && peek(1).type == Tok::Ident) { next(); tn->name += "." + next().text; }
    if (acceptOp("[")) {
        while (!isOp("]")) { tn->args.push_back(parseType()); if (!acceptOp(",")) break; }
        expectOp("]");
    } else if (isOp("<") && !peek().spaceBefore) {
        next();
        while (!isOp(">") && !isOp(">>")) { tn->args.push_back(parseType()); if (!acceptOp(",")) break; }
        expectCloseAngle();
    } else if (isOp("<")) {
        next();
        while (!isOp(">") && !isOp(">>")) { tn->args.push_back(parseType()); if (!acceptOp(",")) break; }
        expectCloseAngle();
    }
    return tn;
}

// ======================================================================= wyrażenia
Node* Parser::parseExprOrStar() {
    if (isOp("*")) {
        const Token& tk = next();
        Node* s = mk(NK::Starred, tk);
        s->a = parseBitOr();
        return s;
    }
    return parseExpr();
}

Node* Parser::parseExprList(bool allowStar) {
    const Token& tk = peek();
    Node* first = allowStar ? parseExprOrStar() : parseExpr();
    if (!isOp(",")) {
        if (first->k == NK::Starred) failAt(tk, "wyrażenie '*' może wystąpić tylko w krotce lub liście");
        return first;
    }
    Node* tup = mk(NK::Tuple, tk);
    tup->list.push_back(first);
    while (acceptOp(",")) {
        if (isNL() || isOp("=") || isOp(";") || isOp("}") || isOp(")") || peek().type == Tok::End) break;
        tup->list.push_back(allowStar ? parseExprOrStar() : parseExpr());
    }
    return tup;
}

Node* Parser::parseExpr() {
    if (isKw("lambda")) return parseLambda();
    if (shortLambdaAhead()) return parseShortLambda();
    if (isKw("from") && peek(1).type == Tok::Ident && (isKw("in", 2) || isOp(":", 2))) return parseQuery(false);
    if (isKw("parallel") && (isKw("from", 1) || isOp("(", 1))) { next(); return parseQuery(true); }
    if (isKw("yield")) {
        const Token& tk = next();
        if (funcs.empty()) failAt(tk, "'yield' poza funkcją");
        funcs.back()->hasYield = true;
        Node* y = mk(NK::Yield, tk);
        if (acceptKw("from")) { y->flag = true; y->a = parseExpr(); }
        else if (!isNL() && !isOp(")") && !isOp("}") && !isOp(";") && peek().type != Tok::End) y->a = parseExprList(false);
        return y;
    }
    const Token& tk = peek();
    Node* e = parseTernary();
    if (isOp(":=")) {
        if (e->k != NK::Name) failAt(tk, "lewa strona ':=' musi być nazwą");
        next();
        Node* w = mk(NK::Walrus, tk);
        w->name = e->name;
        w->a = parseExpr();
        return w;
    }
    return e;
}

Node* Parser::parseTernary() {
    const Token& tk = peek();
    Node* e = parseCoalesce();
    if (isKw("if")) {
        next();
        Node* n = mk(NK::Ternary, tk);
        n->a = e;
        n->b = parseCoalesce();
        expectKw("else");
        n->c = parseExpr();
        return n;
    }
    return e;
}

Node* Parser::parseCoalesce() {
    Node* e = parseOr();
    while (isOp("??")) {
        const Token& tk = next();
        Node* n = mk(NK::Coalesce, tk);
        n->a = e; n->b = parseOr();
        e = n;
    }
    return e;
}

Node* Parser::parseOr() {
    Node* e = parseAnd();
    while (isKw("or")) {
        const Token& tk = next();
        Node* n = mk(NK::Or, tk);
        n->a = e; n->b = parseAnd();
        e = n;
    }
    return e;
}

Node* Parser::parseAnd() {
    Node* e = parseNot();
    while (isKw("and")) {
        const Token& tk = next();
        Node* n = mk(NK::And, tk);
        n->a = e; n->b = parseNot();
        e = n;
    }
    return e;
}

Node* Parser::parseNot() {
    if (isKw("not")) {
        const Token& tk = next();
        Node* n = mk(NK::Not, tk);
        n->a = parseNot();
        return n;
    }
    return parseComparison();
}

Node* Parser::parseComparison() {
    const Token& tk = peek();
    Node* e = parseBitOr();
    Node* cmp = nullptr;
    for (;;) {
        int op = 0;
        if (isOp("==")) op = OP_EQ; else if (isOp("!=")) op = OP_NE;
        else if (isOp("<")) op = OP_LT; else if (isOp("<=")) op = OP_LE;
        else if (isOp(">")) op = OP_GT; else if (isOp(">=")) op = OP_GE;
        else if (isKw("in")) op = OP_IN;
        else if (isKw("not") && isKw("in", 1)) { next(); op = OP_NOTIN; }
        else if (isKw("is")) { if (isKw("not", 1)) { next(); op = OP_ISNOT; } else op = OP_IS; }
        if (!op) break;
        next();
        if (!cmp) { cmp = mk(NK::Compare, tk); cmp->list.push_back(e); }
        cmp->names.push_back(op);
        cmp->list.push_back(parseBitOr());
    }
    return cmp ? cmp : e;
}

#define BINLEVEL(NAME, SUB, ...)                                              \
    Node* Parser::NAME() {                                                    \
        Node* e = SUB();                                                      \
        static const std::pair<const char*, int> ops[] = {__VA_ARGS__};       \
        for (;;) {                                                            \
            int op = 0;                                                       \
            for (auto& o : ops) if (isOp(o.first)) { op = o.second; break; }  \
            if (!op) return e;                                                \
            const Token& tk = next();                                         \
            Node* n = mk(NK::Binary, tk);                                     \
            n->op = op; n->a = e; n->b = SUB();                               \
            e = n;                                                            \
        }                                                                     \
    }

BINLEVEL(parseBitOr, parseBitXor, {"|", OP_BOR})
// XOR bitowy to słowo kluczowe 'xor' ('^' oznacza potęgę)
Node* Parser::parseBitXor() {
    Node* e = parseBitAnd();
    while (isKw("xor")) {
        const Token& tk = next();
        Node* n = mk(NK::Binary, tk);
        n->op = OP_BXOR; n->a = e; n->b = parseBitAnd();
        e = n;
    }
    return e;
}
BINLEVEL(parseBitAnd, parseShift, {"&", OP_BAND})
BINLEVEL(parseShift, parseRange, {"<<", OP_SHL}, {">>", OP_SHR})
BINLEVEL(parseArith, parseTerm, {"+", OP_ADD}, {"-", OP_SUB})
BINLEVEL(parseTermOps, parseUnary, {"*", OP_MUL}, {"/", OP_DIV}, {"//", OP_FLOORDIV}, {"%", OP_MOD}, {"@", OP_MATMUL},
         {".*", OP_EMUL}, {"./", OP_EDIV})

// A \ b (jak w MATLAB-ie) == mldivide(A, b); ten sam priorytet co mnożenie
Node* Parser::parseTerm() {
    Node* e = parseTermOps();
    while (isOp("\\")) {
        const Token& tk = next();
        Node* call = mk(NK::Call, tk);
        Node* fn = mk(NK::Name, tk); fn->name = intern("mldivide");
        call->a = fn;
        for (Node* x : {e, parseTermOps()}) { Node* ap = mk(NK::ArgPos, tk); ap->a = x; call->list.push_back(ap); }
        e = call;
        // dalsze * / po prawej stronie: A \ b * 2 == (A \ b) * 2
        while (isOp("*") || isOp("/") || isOp(".*") || isOp("./") || isOp("@")) {
            const Token& ot = next();
            Node* n = mk(NK::Binary, ot);
            n->op = ot.text == "*" ? OP_MUL : ot.text == "/" ? OP_DIV : ot.text == ".*" ? OP_EMUL : ot.text == "./" ? OP_EDIV : OP_MATMUL;
            n->a = e; n->b = parseUnary();
            e = n;
        }
    }
    return e;
}

// Zakres domknięty: 1 to 10 (1..10 włącznie), 0 to 100 step 5, 10 to 1 step -1.
Node* Parser::parseRange() {
    const Token& tk = peek();
    Node* e = parseArith();
    if (isId("to")) {
        next();
        Node* n = mk(NK::Range, tk);
        n->a = e;
        n->b = parseArith();
        n->flag = true;
        if (isId("step")) { next(); n->c = parseArith(); }
        return n;
    }
    if (isOp("..") || isOp("..="))
        fail("operator zakresu '" + peek().text + "' nie istnieje — użyj 'a to b' (włącznie z b) albo range(a, b) (bez b)");
    return e;
}

Node* Parser::parseUnary() {
    if (isId("move") && peek(1).type == Tok::Ident && !peek(1).text.empty()) {   // move x
        static const std::unordered_set<std::string> clause = {"desc", "asc", "on", "equals", "by", "into", "reduce", "to", "step"};
        if (!clause.count(peek(1).text) && !kQueryClauses.count(peek(1).text)) {
            const Token& mt = next();
            Node* n = mk(NK::Move, mt);
            n->a = mk(NK::Name, peek());
            n->a->name = expectIdent();
            if (isOp(".") || isOp("?.") || isOp("[") || isOp("(")) fail("'move' przenosi całą zmienną — zapis: move nazwa");
            return n;
        }
    }
    if (isOp("-") || isOp("+") || isOp("~")) {
        const Token& tk = next();
        Node* n = mk(NK::Unary, tk);
        n->op = tk.text == "-" ? OP_NEG : tk.text == "+" ? OP_POS : OP_INV;
        n->a = parseUnary();
        // stałe ujemne zwijamy od razu
        if (n->op == OP_NEG && n->a->k == NK::Int) {
            if (n->a->s.compare(0, 4, "big:") == 0) n->a->s.insert(4, "-");
            else n->a->ival = -n->a->ival;
            return n->a;
        }
        if (n->op == OP_NEG && n->a->k == NK::Float) { n->a->fval = -n->a->fval; return n->a; }
        return n;
    }
    return parsePower();
}

// Potęga: 2 ^ 10 (alias: 2 ** 10). Prawostronnie łączna, wiąże mocniej niż minus: -2 ^ 2 == -4.
Node* Parser::parsePower() {
    Node* e = parseAwait();
    if (isOp("^") || isOp("**") || isOp(".^")) {
        const Token& tk = next();
        Node* n = mk(NK::Binary, tk);
        n->op = tk.text == ".^" ? OP_EPOW : OP_POW; n->a = e; n->b = parseUnary();
        // `0xFF ^ maska` — w starym kodzie (i w Pythonie) '^' było XOR-em; w Axiom to potęga
        auto bitLiteral = [](Node* x) { return x->k == NK::Int && (x->op == 16 || x->op == 2 || x->op == 8); };
        if (tk.text == "^" && (bitLiteral(e) || bitLiteral(n->b))) n->flag2 = true;
        return n;
    }
    return e;
}

Node* Parser::parseAwait() {
    if (isKw("await")) {
        const Token& tk = next();
        Node* n = mk(NK::Await, tk);
        n->a = parseAwait();
        return n;
    }
    if (isKw("spawn")) {
        const Token& tk = next();
        Node* n = mk(NK::Spawn, tk);
        n->a = parsePostfix();
        if (n->a->k != NK::Call) failAt(tk, "'spawn' wymaga wywołania funkcji");
        return n;
    }
    return parsePostfix();
}

Node* Parser::parsePostfix() {
    Node* e = parsePrimary();
    for (;;) {
        if (isOp("(")) { const Token& tk = next(); e = parseCallArgs(e, tk); continue; }
        if (isOp("[")) { const Token& tk = next(); e = parseSubscript(e, tk); continue; }
        if (isKw("with") && isOp("{", 1)) {   // p with { x = 5 } — kopia z podmienionymi polami
            const Token& tk = next();
            next();
            Node* call = mk(NK::Call, tk);
            Node* fn = mk(NK::Name, tk); fn->name = intern("__with__");
            call->a = fn;
            Node* ap = mk(NK::ArgPos, tk); ap->a = e; call->list.push_back(ap);
            bool saved = noBrace; noBrace = false;
            for (;;) {
                skipNL();
                if (acceptOp("}")) break;
                const Token& nt = peek();
                if (!((nt.type == Tok::Ident || nt.type == Tok::Keyword || nt.type == Tok::String) && isOp("=", 1)))
                    fail("w 'with { ... }' oczekiwano 'pole = wartość', napotkano " + tokDesc(nt));
                Node* kw = mk(NK::ArgKw, nt);
                kw->name = intern(next().text);
                next();
                kw->a = parseExpr();
                call->list.push_back(kw);
                skipNL();
                if (acceptOp(",") || acceptOp(";")) continue;
                expectOp("}", "zamykające 'with { ... }'");
                break;
            }
            noBrace = saved;
            e = call;
            continue;
        }
        if (isOp("'")) {   // A' — transpozycja sprzężona jak w MATLAB-ie (dla macierzy rzeczywistej to samo co A.T)
            const Token& tk = next();
            Node* n = mk(NK::Attr, tk);
            n->a = e;
            n->name = intern("H");
            e = n;
            continue;
        }
        // typ generyczny w wyrażeniu: List<int>(), Box<Osoba>(x), maks<i32>(a, b), obj.map<str>(f),
        // isinstance(x, List<int>) — '<' bez spacji przed nim, lista typów, '>' i dalej
        // '(' ')' ',' '.' ';' ']' '}' (inaczej to zwykłe porównanie)
        if (isOp("<") && !peek().spaceBefore && (e->k == NK::Name || e->k == NK::Attr)) {
            size_t save = p, savedSplits = splitAngles.size();
            bool ok = false;
            std::vector<TypeNode*> targs;
            const Token& lt = peek();
            try {
                next();
                while (!isOp(">") && !isOp(">>")) { targs.push_back(parseType()); if (!acceptOp(",")) break; }
                if (!targs.empty() && isOp(">")) {
                    const Token& after = peek(1);
                    static const std::unordered_set<std::string> follow = {"(", ")", ",", ".", ";", "]", "}", "?."};
                    static const std::unordered_set<std::string> followKw = {"is", "in", "and", "or", "if", "else", "not"};
                    if (after.type == Tok::End || (after.type == Tok::Op && follow.count(after.text)) ||
                        (after.type == Tok::Keyword && followKw.count(after.text))) { next(); ok = true; }
                }
            } catch (SyntaxError&) {}
            if (ok) {
                Node* g = mk(NK::GenericInst, lt);
                g->a = e;
                g->type = new TypeNode();
                g->type->name = "<>";
                g->type->args = targs;
                e = g;
                continue;
            }
            p = save;
            while (splitAngles.size() > savedSplits) { t[splitAngles.back()].text = ">>"; splitAngles.pop_back(); }
        }
        if (isOp(".") || isOp("?.")) {
            const Token& tk = next();
            Node* n = mk(NK::Attr, tk);
            n->flag = tk.text == "?.";
            n->a = e;
            if (peek().type == Tok::Ident || peek().type == Tok::Keyword) n->name = intern(next().text);
            else if (peek().type == Tok::Int) n->name = intern(std::to_string(next().ival));  // t.0
            else fail("oczekiwano nazwy atrybutu po '.'");
            e = n;
            continue;
        }
        break;
    }
    return e;
}

static bool containsPlaceholder(Node* n, int us) {
    if (!n) return false;
    switch (n->k) {
        case NK::Name: return n->name == us;
        case NK::Lambda: case NK::Query: case NK::ListComp: case NK::SetComp: case NK::DictComp:
        case NK::GenComp: return false;
        case NK::Call:
            return containsPlaceholder(n->a, us);
        default: break;
    }
    if (containsPlaceholder(n->a, us) || containsPlaceholder(n->b, us) ||
        containsPlaceholder(n->c, us) || containsPlaceholder(n->d, us)) return true;
    for (Node* x : n->list) if (containsPlaceholder(x, us)) return true;
    for (Node* x : n->list2) if (containsPlaceholder(x, us)) return true;
    return false;
}

Node* Parser::wrapPlaceholder(Node* e) {
    static int us = intern("_");
    if (!containsPlaceholder(e, us)) return e;
    Node* lam = new Node(NK::Lambda, e->line, e->col);
    FuncDecl* fd = new FuncDecl();
    fd->name = "<lambda _>";
    fd->nameId = intern(fd->name);
    fd->line = e->line;
    Param pr; pr.name = us;
    fd->params.push_back(pr);
    fd->body = e;
    fd->exprBody = true;
    lam->fn = fd;
    return lam;
}

Node* Parser::parseCallArgs(Node* callee, const Token& tk) {
    Node* call = mk(NK::Call, tk);
    call->a = callee;
    bool saved = noBrace; noBrace = false;
    while (!isOp(")")) {
        const Token& at = peek();
        Node* arg;
        if (acceptOp("**")) { arg = mk(NK::ArgDStar, at); arg->a = parseExpr(); }
        else if (acceptOp("*")) { arg = mk(NK::ArgStar, at); arg->a = parseExpr(); }
        else if ((peek().type == Tok::Ident || peek().type == Tok::Keyword) && isOp("=", 1)) {
            arg = mk(NK::ArgKw, at);
            arg->name = intern(next().text);
            next();
            arg->a = wrapPlaceholder(parseExpr());
        } else {
            arg = mk(NK::ArgPos, at);
            Node* e = parseExpr();
            if (isKw("for")) {
                Node* g = mk(NK::GenComp, at);
                g->a = e;
                parseCompFors(g);
                e = g;
            }
            arg->a = wrapPlaceholder(e);
        }
        call->list.push_back(arg);
        if (!acceptOp(",")) break;
    }
    expectOp(")", "zamykające wywołanie");
    noBrace = saved;
    return call;
}

Node* Parser::parseSubscript(Node* obj, const Token& tk) {
    Node* n = mk(NK::Index, tk);
    n->a = obj;
    bool saved = noBrace; noBrace = false;
    endCtx.push_back({obj, 0, {}});
    for (;;) {
        endCtx.back().dim = (int)n->list.size();
        const Token& st = peek();
        Node* item;
        Node* lo = nullptr;
        if (!isOp(":")) lo = parseExpr();
        if (isOp(":")) {
            next();
            item = mk(NK::Slice, st);
            item->a = lo;
            if (!isOp(":") && !isOp("]") && !isOp(",")) item->b = parseExpr();
            if (acceptOp(":")) {
                if (!isOp("]") && !isOp(",")) item->c = parseExpr();
            }
        } else item = lo;
        n->list.push_back(item);
        if (!acceptOp(",")) break;
        if (isOp("]")) break;
    }
    for (Node* c : endCtx.back().counts) c->ival = (int64_t)n->list.size();
    endCtx.pop_back();
    expectOp("]", "zamykające indeks");
    noBrace = saved;
    return n;
}

void Parser::parseCompFors(Node* comp) {
    while (isKw("for") || (isKw("async") && isKw("for", 1))) {
        if (isKw("async")) next();
        const Token& tk = next();
        Node* cf = mk(NK::CompFor, tk);
        cf->a = parseTargetList();
        expectKw("in");
        cf->b = parseOr();
        while (isKw("if")) { next(); cf->list.push_back(parseOr()); }
        comp->list.push_back(cf);
    }
}

void Parser::inferTupleNames(Node* tup) {
    if (tup->k != NK::Tuple) return;
    bool any = false;
    std::vector<int> nm(tup->list.size(), -1);
    for (size_t i = 0; i < tup->list.size(); i++) {
        if (i < tup->names.size() && tup->names[i] >= 0) { nm[i] = tup->names[i]; any = true; continue; }
        Node* x = tup->list[i];
        if (x->k == NK::Name) nm[i] = x->name;
        else if (x->k == NK::Attr) nm[i] = x->name;
        if (nm[i] >= 0) any = true;
    }
    if (any) tup->names = nm;
}

Node* Parser::parseParenthesized() {
    const Token& tk = t[p - 1];
    bool saved = noBrace; noBrace = false;
    Node* res;
    if (acceptOp(")")) { res = mk(NK::Tuple, tk); noBrace = saved; return res; }
    // krotka nazwana / rekord anonimowy: (x = 1, y = 2)
    bool named = false;
    Node* tup = mk(NK::Tuple, tk);
    auto parseItem = [&]() -> Node* {
        if (peek().type == Tok::Ident && isOp("=", 1)) {
            int nm = intern(next().text);
            next();
            named = true;
            tup->names.resize(tup->list.size(), -1);
            tup->names.push_back(nm);
            return parseExpr();
        }
        if (!tup->names.empty()) tup->names.push_back(-1);
        return parseExprOrStar();
    };
    Node* first = parseItem();
    if (isKw("for") && !named) {
        Node* g = mk(NK::GenComp, tk);
        g->a = first;
        parseCompFors(g);
        expectOp(")");
        noBrace = saved;
        return g;
    }
    if (!isOp(",") && !named) {
        expectOp(")");
        noBrace = saved;
        if (first->k == NK::Starred) failAt(tk, "'*' poza krotką");
        return first;
    }
    tup->list.push_back(first);
    while (acceptOp(",")) {
        if (isOp(")")) break;
        tup->list.push_back(parseItem());
    }
    if (!tup->names.empty()) tup->names.resize(tup->list.size(), -1);
    expectOp(")", "zamykające krotkę");
    noBrace = saved;
    if (named) inferTupleNames(tup);
    return tup;
}

Node* Parser::parseListLiteral() {
    const Token& tk = t[p - 1];
    bool saved = noBrace; noBrace = false;
    Node* n = mk(NK::List, tk);
    if (acceptOp("]")) { noBrace = saved; return n; }
    Node* first = parseExprOrStar();
    if (isKw("for")) {
        n->k = NK::ListComp;
        n->a = first;
        parseCompFors(n);
        expectOp("]");
        noBrace = saved;
        return n;
    }
    n->list.push_back(first);
    while (acceptOp(",")) {
        if (isOp("]")) break;
        n->list.push_back(parseExprOrStar());
    }
    expectOp("]", "zamykające listę");
    noBrace = saved;
    return n;
}

Node* Parser::parseDictLiteral() {
    const Token& tk = t[p - 1];
    bool saved = noBrace; noBrace = false;
    Node* n = mk(NK::Dict, tk);
    skipNL();
    if (isOp("}")) failAt(tk, "'{}' w wyrażeniu jest niejednoznaczne: pusty słownik to '{:}', pusty zbiór to 'set{}'");
    if (acceptOp(":")) { skipNL(); expectOp("}"); noBrace = saved; return n; }
    for (;;) {
        skipNL();
        if (isOp("}")) break;
        if (acceptOp("**")) {
            n->list.push_back(nullptr);
            n->list2.push_back(parseExpr());
        } else {
            Node* k = parseExpr();
            skipNL();
            expectOp(":", "w literale słownika");
            skipNL();
            Node* v = parseExpr();
            skipNL();
            if (isKw("for") && n->list.empty()) {
                n->k = NK::DictComp;
                n->a = k; n->b = v;
                parseCompFors(n);
                skipNL();
                expectOp("}");
                noBrace = saved;
                return n;
            }
            n->list.push_back(k);
            n->list2.push_back(v);
        }
        skipNL();
        if (!acceptOp(",")) break;
    }
    skipNL();
    expectOp("}", "zamykające słownik");
    noBrace = saved;
    return n;
}

Node* Parser::parseSetLiteral(const Token& tk) {
    bool saved = noBrace; noBrace = false;
    Node* n = mk(NK::Set, tk);
    skipNL();
    if (acceptOp("}")) { noBrace = saved; return n; }
    Node* first = parseExprOrStar();
    skipNL();
    if (isKw("for")) {
        n->k = NK::SetComp;
        n->a = first;
        parseCompFors(n);
        skipNL();
        expectOp("}");
        noBrace = saved;
        return n;
    }
    n->list.push_back(first);
    while (acceptOp(",")) {
        skipNL();
        if (isOp("}")) break;
        n->list.push_back(parseExprOrStar());
        skipNL();
    }
    skipNL();
    expectOp("}", "zamykające zbiór");
    noBrace = saved;
    return n;
}

Node* Parser::parseLambda() {
    const Token& tk = next();  // lambda
    Node* n = mk(NK::Lambda, tk);
    FuncDecl* fd = new FuncDecl();
    fd->name = "<lambda>";
    fd->nameId = intern(fd->name);
    fd->line = tk.line;
    if (acceptOp("(")) parseParams(fd, ")");
    else if (peek().type == Tok::Ident) {
        do {
            Param pr; pr.name = expectIdent("parametr lambdy");
            fd->params.push_back(pr);
        } while (acceptOp(","));
    }
    if (acceptOp("->")) fd->ret = parseType();
    fd->needs = lambdaNeeds();
    n->fn = fd;
    if (acceptOp("=>")) {
        fd->exprBody = true;
        funcs.push_back(fd);
        fd->body = parseExpr();
        funcs.pop_back();
        return n;
    }
    if (isOp("{")) {
        funcs.push_back(fd);
        bool saved = noBrace; noBrace = false;
        bool savedCB = classBody; classBody = false;
        fd->body = parseBlock(false);
        classBody = savedCB;
        noBrace = saved;
        funcs.pop_back();
        return n;
    }
    fail("oczekiwano '=>' lub '{' w lambdzie");
}

Node* Parser::parseIfExpr() {
    const Token& tk = t[p - 1];
    Node* n = mk(NK::IfExpr, tk);
    n->list.push_back(parseCond());
    n->list2.push_back(parseBlock());
    while (kwAfterNL("elif")) {
        next();
        n->list.push_back(parseCond());
        n->list2.push_back(parseBlock());
    }
    if (!kwAfterNL("else")) fail("wyrażenie 'if' wymaga gałęzi 'else'");
    next();
    if (acceptKw("if")) {
        Node* inner = parseIfExpr();
        Node* blk = new Node(NK::Block, inner->line, inner->col);
        blk->flag = true;
        Node* es = new Node(NK::ExprStmt, inner->line, inner->col);
        es->a = inner;
        blk->list.push_back(es);
        n->c = blk;
    } else n->c = parseBlock();
    return n;
}

Node* Parser::parseFString(const Token& tk) {
    Node* n = mk(NK::FStr, tk);
    const std::string& s = tk.text;
    std::string lit;
    size_t i = 0;
    auto flushLit = [&]() {
        if (lit.empty()) return;
        Node* l = mk(NK::Str, tk);
        l->s = lit;
        n->list.push_back(l);
        lit.clear();
    };
    while (i < s.size()) {
        char c = s[i];
        if (c == '{' && i + 1 < s.size() && s[i + 1] == '{') { lit += '{'; i += 2; continue; }
        if (c == '}' && i + 1 < s.size() && s[i + 1] == '}') { lit += '}'; i += 2; continue; }
        if (c != '{') { lit += c; i++; continue; }
        flushLit();
        // znajdź koniec wyrażenia
        size_t j = i + 1;
        int depth = 0;
        size_t exprEnd = std::string::npos, convPos = std::string::npos, specPos = std::string::npos;
        while (j < s.size()) {
            char d = s[j];
            if (d == '"' || d == '\'') {
                char q = d; j++;
                while (j < s.size() && s[j] != q) j++;
                j++;
                continue;
            }
            if (d == '(' || d == '[' || d == '{') depth++;
            else if ((d == ')' || d == ']') && depth > 0) depth--;
            else if (d == '}') {
                if (depth == 0) break;
                depth--;
            } else if (depth == 0 && exprEnd == std::string::npos) {
                if (d == '!' && j + 1 < s.size() && s[j + 1] != '=') { exprEnd = j; convPos = j + 1; }
                else if (d == ':' && !(j + 1 < s.size() && s[j + 1] == '=')) { exprEnd = j; specPos = j + 1; }
            } else if (depth == 0 && d == ':' && convPos != std::string::npos && specPos == std::string::npos) {
                specPos = j + 1;
            }
            j++;
        }
        if (j >= s.size()) failAt(tk, "niezamknięte '{' w f-stringu");
        if (exprEnd == std::string::npos) exprEnd = j;
        std::string expr = s.substr(i + 1, exprEnd - i - 1);
        Node* part = mk(NK::FmtPart, tk);
        if (convPos != std::string::npos) part->op = s[convPos];
        if (specPos != std::string::npos) part->s = s.substr(specPos, j - specPos);
        // debug: {x=}
        bool debug = false;
        {
            size_t e = expr.find_last_not_of(" ");
            if (e != std::string::npos && expr[e] == '=' && e > 0 && expr[e - 1] != '=' && expr[e - 1] != '!' &&
                expr[e - 1] != '<' && expr[e - 1] != '>') {
                debug = true;
                Node* l = mk(NK::Str, tk);
                l->s = expr;
                n->list.push_back(l);
                expr = expr.substr(0, e);
                if (!part->op) part->op = 'r';
            }
        }
        (void)debug;
        Lexer lx(expr, file, tk.line - 1, tk.col);
        Parser sub(lx.run(), file);
        sub.funcs = funcs;
        part->a = sub.parseSingleExpr();
        n->list.push_back(part);
        i = j + 1;
    }
    flushLit();
    return n;
}

Node* Parser::parsePrimary() {
    const Token& tk = peek();
    switch (tk.type) {
        case Tok::Int: {
            next();
            Node* n = mk(NK::Int, tk);
            n->ival = tk.ival;
            n->s = tk.suffix == "big" ? "big:" + tk.text : tk.suffix;
            n->op = tk.base;
            return n;
        }
        case Tok::Float: {
            next();
            Node* n = mk(NK::Float, tk);
            n->fval = tk.fval;
            n->s = tk.suffix;
            return n;
        }
        case Tok::String: case Tok::FString: {
            if (tk.suffix == "b") {   // literał bajtowy b"..." (sklejany tylko z innymi bajtowymi)
                next();
                Node* n = mk(NK::Str, tk);
                n->s = tk.text;
                n->flag = true;
                while (peek().type == Tok::String && peek().suffix == "b") n->s += next().text;
                if (peek().type == Tok::String || peek().type == Tok::FString)
                    fail("nie można skleić literału bajtowego b\"...\" z tekstem");
                return n;
            }
            // sklejanie sąsiednich literałów: "a" "b"
            std::vector<Node*> parts;
            bool anyF = false;
            while ((peek().type == Tok::String || peek().type == Tok::FString) && peek().suffix != "b") {
                const Token& st = next();
                if (st.type == Tok::FString) { anyF = true; parts.push_back(parseFString(st)); }
                else { Node* s = mk(NK::Str, st); s->s = st.text; parts.push_back(s); }
            }
            if (!anyF) {
                Node* n = parts[0];
                for (size_t i = 1; i < parts.size(); i++) n->s += parts[i]->s;
                return n;
            }
            Node* n = mk(NK::FStr, tk);
            for (Node* x : parts) {
                if (x->k == NK::FStr) for (Node* y : x->list) n->list.push_back(y);
                else n->list.push_back(x);
            }
            return n;
        }
        case Tok::Ident: {
            next();
            if (tk.text == "end" && !endCtx.empty()) {   // A[end] -> __end__(A, wymiar, liczba indeksów)
                EndCtx& ec = endCtx.back();
                Node* call = mk(NK::Call, tk);
                Node* fn = mk(NK::Name, tk); fn->name = intern("__end__");
                call->a = fn;
                Node* dim = mk(NK::Int, tk); dim->ival = ec.dim;
                Node* cnt = mk(NK::Int, tk); cnt->ival = 1;
                ec.counts.push_back(cnt);
                for (Node* x : {ec.obj, dim, cnt}) { Node* ap = mk(NK::ArgPos, tk); ap->a = x; call->list.push_back(ap); }
                return call;
            }
            if (tk.text == "mat" && isOp("[") && !peek().spaceBefore) {   // literał macierzy: mat[1, 2; 3, 4]
                next();
                Node* n = mk(NK::MatLit, tk);
                bool saved = noBrace; noBrace = false;
                int inRow = 0;
                skipNL();
                while (!isOp("]")) {
                    if (acceptOp(";")) { n->names.push_back(inRow); inRow = 0; skipNL(); continue; }
                    n->list.push_back(parseExpr());
                    inRow++;
                    skipNL();
                    if (acceptOp(",")) { skipNL(); continue; }
                    if (!isOp(";") && !isOp("]")) fail("oczekiwano ',' ';' lub ']' w literale macierzy, napotkano " + tokDesc(peek()));
                }
                next();
                if (inRow) n->names.push_back(inRow);
                noBrace = saved;
                return n;
            }
            if (tk.text == "set" && isOp("{") && !peek().spaceBefore && !noBrace) {
                next();
                return parseSetLiteral(tk);
            }
            Node* n = mk(NK::Name, tk);
            n->name = intern(tk.text);
            return n;
        }
        case Tok::Keyword: {
            const std::string& k = tk.text;
            if (k == "this") {
                if (!inMethod()) fail("'this' może wystąpić tylko wewnątrz metody ('met') lub konstruktora ('con')");
                next();
                Node* n = mk(NK::Name, tk);
                static const int thisId = intern("this");
                n->name = thisId;
                return n;
            }
            if (k == "none") { next(); return mk(NK::None, tk); }
            if (k == "true") { next(); return mk(NK::True, tk); }
            if (k == "false") { next(); return mk(NK::False, tk); }
            if (k == "if") { next(); return parseIfExpr(); }
            if (k == "match") { next(); return parseMatch(true); }
            if (k == "do") {
                next();
                Node* n = mk(NK::DoBlock, tk);
                n->a = parseBlock(true);
                return n;
            }
            if (k == "lambda") return parseLambda();
            if (k == "from" && peek(1).type == Tok::Ident && (isKw("in", 2) || isOp(":", 2))) return parseQuery(false);
            if (k == "parallel" && (isKw("from", 1) || isOp("(", 1))) { next(); return parseQuery(true); }
            if (k == "yield") return parseExpr();
            break;
        }
        case Tok::Op: {
            const std::string& o = tk.text;
            if (o == "(") { next(); return parseParenthesized(); }
            if (o == "[") { next(); return parseListLiteral(); }
            if (o == "{") {
                if (noBrace) fail("oczekiwano wyrażenia przed '{'");
                next();
                return parseDictLiteral();
            }
            if (o == "...") { next(); return mk(NK::Ellipsis, tk); }
            break;
        }
        default: break;
    }
    if (tk.type == Tok::Newline) fail("niekompletne wyrażenie — nieoczekiwany koniec linii");
    fail("oczekiwano wyrażenia, napotkano " + tokDesc(tk));
}

// ======================================================================= zapytania (LINQ)
Node* Parser::parseQuery(bool parallel) {
    const Token& tk = peek();
    Node* q = mk(NK::Query, tk);
    q->flag = parallel;
    if (parallel && isOp("(")) {
        const Token& ct = next();
        Node* fake = parseCallArgs(nullptr, ct);
        q->list2 = fake->list;
    }
    skipNL();
    bool saved = noBrace; noBrace = false;
    auto parseFrom = [&]() {
        const Token& ft = next();  // from
        Node* c = mk(NK::QFrom, ft);
        c->name = expectIdent("zmienna zakresu");
        if (acceptOp(":")) c->type = parseType();
        expectKw("in");
        c->a = parseOr();
        q->list.push_back(c);
    };
    if (!isKw("from")) fail("oczekiwano 'from' w zapytaniu");
    parseFrom();
    auto clauseAhead = [&]() -> bool {
        size_t k = 0;
        while (isNL(k)) k++;
        const Token& x = peek(k);
        bool is = (x.type == Tok::Ident && kQueryClauses.count(x.text)) || (x.type == Tok::Keyword && x.text == "from");
        if (is) p += k;
        return is;
    };
    for (;;) {
        if (!clauseAhead()) fail("zapytanie musi kończyć się klauzulą 'select' lub 'group ... by'");
        if (isKw("from")) { parseFrom(); continue; }
        const Token& ct = next();
        const std::string& w = ct.text;
        if (w == "where") { Node* c = mk(NK::QWhere, ct); c->a = parseOr(); q->list.push_back(c); continue; }
        if (w == "let") {
            Node* c = mk(NK::QLet, ct);
            c->name = expectIdent();
            expectOp("=");
            c->a = parseOr();
            q->list.push_back(c);
            continue;
        }
        if (w == "join") {
            Node* c = mk(NK::QJoin, ct);
            c->name = expectIdent("zmienna złączenia");
            if (acceptOp(":")) c->type = parseType();
            expectKw("in");
            c->a = parseOr();
            if (!isId("on")) fail("oczekiwano 'on' w klauzuli join");
            next();
            c->b = parseOr();
            if (!isId("equals")) fail("oczekiwano 'equals' w klauzuli join");
            next();
            c->c = parseOr();
            if (isId("into")) { next(); c->name2 = expectIdent(); }
            q->list.push_back(c);
            continue;
        }
        if (w == "orderby") {
            Node* c = mk(NK::QOrder, ct);
            do {
                c->list.push_back(parseOr());
                int desc = 0;
                if (isId("desc")) { next(); desc = 1; }
                else if (isId("asc")) next();
                c->names.push_back(desc);
            } while (acceptOp(","));
            q->list.push_back(c);
            continue;
        }
        if (w == "distinct") {
            Node* c = mk(NK::QDistinct, ct);
            if (isId("by")) { next(); c->a = parseOr(); }
            q->list.push_back(c);
            continue;
        }
        if (w == "take" || w == "skip") {
            Node* c = mk(w == "take" ? NK::QTake : NK::QSkip, ct);
            c->flag = acceptKw("while");
            c->a = parseOr();
            q->list.push_back(c);
            continue;
        }
        if (w == "select") {
            Node* c = mk(NK::QSelect, ct);
            c->a = parseExpr();
            inferTupleNames(c->a);
            q->list.push_back(c);
        } else if (w == "group") {
            Node* c = mk(NK::QGroup, ct);
            c->a = parseOr();
            if (!isId("by")) fail("oczekiwano 'by' w klauzuli group");
            next();
            c->b = parseOr();
            q->list.push_back(c);
        } else fail("nieznana klauzula zapytania '" + w + "'");
        // kontynuacja `into`
        if (identAfterNL("into")) {
            next();
            q->list.back()->name2 = expectIdent("nazwa kontynuacji");
            continue;
        }
        break;
    }
    noBrace = saved;
    return q;
}

// ======================================================================= wzorce
Node* Parser::parsePattern() {
    const Token& tk = peek();
    Node* pt = parseOrPattern();
    if (acceptKw("as")) {
        Node* n = mk(NK::PAs, tk);
        n->a = pt;
        n->name = expectIdent();
        return n;
    }
    return pt;
}

Node* Parser::parseOrPattern() {
    const Token& tk = peek();
    Node* first = parseClosedPattern();
    if (!isOp("|")) return first;
    Node* n = mk(NK::POr, tk);
    n->list.push_back(first);
    while (acceptOp("|")) n->list.push_back(parseClosedPattern());
    return n;
}

Node* Parser::parseClosedPattern() {
    const Token& tk = peek();
    if (tk.type == Tok::Ident && tk.text == "_" ) { next(); return mk(NK::PWild, tk); }
    if (tk.type == Tok::Int || tk.type == Tok::Float || tk.type == Tok::String ||
        (tk.type == Tok::Op && tk.text == "-") ||
        (tk.type == Tok::Keyword && (tk.text == "none" || tk.text == "true" || tk.text == "false"))) {
        Node* n = mk(NK::PValue, tk);
        n->a = parseArith();
        if (isOp("..") || isOp("..="))
            fail("operator zakresu '" + peek().text + "' nie istnieje — we wzorcu użyj 'case 1 to 10'");
        if (isId("to")) {                     // wzorzec zakresu: case 1 to 10 (włącznie)
            next();
            Node* r = mk(NK::Range, tk);
            r->a = n->a; r->b = parseArith(); r->flag = true;
            n->a = r;
            n->flag = true;
        }
        return n;
    }
    if (tk.type == Tok::Op && tk.text == "*") {
        next();
        Node* n = mk(NK::PStar, tk);
        n->name = expectIdent();
        return n;
    }
    if (acceptOp("[") || (tk.type == Tok::Op && tk.text == "(")) {
        bool paren = tk.text == "(";
        if (paren) next();
        const char* close = paren ? ")" : "]";
        Node* n = mk(NK::PSeq, tk);
        if (acceptOp(close)) return n;
        Node* first = parsePattern();
        if (paren && acceptOp(")")) return first;   // grupowanie
        n->list.push_back(first);
        while (acceptOp(",")) {
            if (isOp(close)) break;
            n->list.push_back(parsePattern());
        }
        expectOp(close);
        return n;
    }
    if (acceptOp("{")) {
        Node* n = mk(NK::PMap, tk);
        skipNL();
        while (!isOp("}")) {
            n->list.push_back(parseArith());
            expectOp(":");
            n->list2.push_back(parsePattern());
            skipNL();
            if (!acceptOp(",")) break;
            skipNL();
        }
        expectOp("}");
        return n;
    }
    if (tk.type == Tok::Ident) {
        Node* e = mk(NK::Name, tk);
        e->name = intern(next().text);
        bool dotted = false;
        while (isOp(".")) {
            const Token& dt = next();
            Node* a = mk(NK::Attr, dt);
            a->a = e;
            a->name = expectIdent();
            e = a;
            dotted = true;
        }
        if (acceptOp("(")) {
            Node* n = mk(NK::PClass, tk);
            n->a = e;
            while (!isOp(")")) {
                if (peek().type == Tok::Ident && isOp("=", 1)) {
                    n->names.push_back(intern(next().text));
                    next();
                    n->list2.push_back(parsePattern());
                } else n->list.push_back(parsePattern());
                if (!acceptOp(",")) break;
            }
            expectOp(")");
            return n;
        }
        if (dotted) {
            Node* n = mk(NK::PValue, tk);
            n->a = e;
            return n;
        }
        Node* n = mk(NK::PCapture, tk);
        n->name = e->name;
        return n;
    }
    fail("oczekiwano wzorca, napotkano " + tokDesc(tk));
}

Node* parseSource(const std::string& src, const std::string& file, bool lenientEnd) {
    Lexer lx(src, file);
    Parser ps(lx.run(), file);
    ps.lenientEnd = lenientEnd;
    return ps.parseProgram();
}

} // namespace ax
