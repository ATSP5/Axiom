// Axiom — lekser.
#pragma once
#include <string>
#include <vector>
#include <stdexcept>

namespace ax {

enum class Tok {
    End, Newline, Ident, Keyword, Int, Float, String, FString, Op
};

struct Token {
    Tok type;
    std::string text;      // identyfikator / słowo kluczowe / operator / zdekodowany literał
    int64_t ival = 0;
    double fval = 0;
    std::string suffix;    // sufiks typu literału (i32, f32...)
    int line = 0, col = 0;
    bool spaceBefore = false;  // czy przed tokenem był biały znak (dla `set{`)
    int base = 10;             // podstawa literału całkowitego (0x.. = 16, 0b.. = 2, 0o.. = 8)
};

struct SyntaxError : std::runtime_error {
    std::string file;
    int line, col;
    SyntaxError(const std::string& msg, std::string f, int l, int c)
        : std::runtime_error(msg), file(std::move(f)), line(l), col(c) {}
    // błąd kontroli przed uruchomieniem (check.cpp): rodzaj ("błąd własności"...) i pozostałe błędy pliku
    std::string kind;
    std::vector<SyntaxError> more;
    std::string report() const;        // "plik:linia:kolumna: rodzaj: opis", po jednym w linii
};

class Lexer {
public:
    Lexer(const std::string& src, std::string file, int lineOffset = 0, int colOffset = 0);
    std::vector<Token> run();

private:
    const std::string& src;
    std::string file;
    size_t p = 0;
    int line = 1, col = 1;
    int colOffset;
    std::vector<char> nest;    // '(' '[' '{'
    std::vector<Token> out;

    char cur() const { return p < src.size() ? src[p] : '\0'; }
    char at(size_t k) const { return p + k < src.size() ? src[p + k] : '\0'; }
    void adv(size_t n = 1);
    [[noreturn]] void fail(const std::string& msg);
    void skipSpaceAndComments();
    void lexNumber(Token& t);
    void lexString(Token& t, char q, bool raw, bool fstr, bool bytes = false);
};

bool isKeyword(const std::string& s);

} // namespace ax
