// Axiom — konwerter MATLAB / Octave (.m) -> Axiom (axiom migrate plik.m).
// Tłumaczy strukturę (function / if / for / while / switch / try / end), literały macierzy, operatory i
// indeksowanie (od 1 -> od 0). Miejsc niejednoznacznych nie zgaduje po cichu: trafiają do raportu.
#include "interp.h"
#include "tools.h"
#include <algorithm>
#include <cctype>
#include <map>
#include <set>

namespace ax {

namespace {

struct MTok {
    enum T { Id, Num, Str, Op, Space } t;
    std::string s;
};

bool idStart(unsigned char c) { return std::isalpha(c) || c == '_' || c >= 0x80; }
bool idChar(unsigned char c) { return std::isalnum(c) || c == '_' || c >= 0x80; }

struct MConv {
    std::vector<std::string>& report;
    int lineNo = 0;
    std::set<std::string> vars;            // zmienne bieżącej funkcji / skryptu
    std::set<std::string> userFns;         // funkcje zdefiniowane w pliku
    std::set<std::string> handles;         // zmienne z uchwytem funkcji (f = @(x) ... / f = @sin): f(3) to wywołanie
    std::vector<std::string> outputs;      // wyjścia bieżącej funkcji
    std::vector<std::string> blocks;       // stos bloków: function if for while switch try
    std::vector<std::string> switchExpr;   // wyrażenia switch
    std::vector<bool> switchFirst;
    std::string out;
    std::string funcs;                     // funkcje: w Axiom muszą być zdefiniowane przed kodem skryptu, który je woła
    bool inFunc = false;
    int indent = 0;

    void warn(const std::string& m) { report.push_back(std::to_string(lineNo) + ": " + m); }
    std::string& cur() { return inFunc ? funcs : out; }
    void emit(const std::string& s) { cur() += std::string((size_t)indent * 4, ' ') + s + "\n"; }

    // ---------------------------------------------------------------- leksyka
    std::vector<MTok> lex(const std::string& s) {
        std::vector<MTok> v;
        size_t i = 0;
        auto prevSignificant = [&]() -> const MTok* {
            for (size_t k = v.size(); k-- > 0;) if (v[k].t != MTok::Space) return &v[k];
            return nullptr;
        };
        while (i < s.size()) {
            unsigned char c = (unsigned char)s[i];
            if (c == ' ' || c == '\t') {
                size_t j = i;
                while (j < s.size() && (s[j] == ' ' || s[j] == '\t')) j++;
                v.push_back({MTok::Space, " "});
                i = j;
                continue;
            }
            if (idStart(c)) {
                size_t j = i;
                while (j < s.size() && idChar((unsigned char)s[j])) j++;
                v.push_back({MTok::Id, s.substr(i, j - i)});
                i = j;
                continue;
            }
            if (std::isdigit(c) || (c == '.' && i + 1 < s.size() && std::isdigit((unsigned char)s[i + 1]))) {
                size_t j = i;
                while (j < s.size() && (std::isdigit((unsigned char)s[j]) || s[j] == '.')) {
                    if (s[j] == '.' && j + 1 < s.size() && (s[j + 1] == '*' || s[j + 1] == '/' || s[j + 1] == '^' || s[j + 1] == '\'')) break;
                    j++;
                }
                if (j < s.size() && (s[j] == 'e' || s[j] == 'E')) {
                    size_t k = j + 1;
                    if (k < s.size() && (s[k] == '+' || s[k] == '-')) k++;
                    if (k < s.size() && std::isdigit((unsigned char)s[k])) { j = k; while (j < s.size() && std::isdigit((unsigned char)s[j])) j++; }
                }
                std::string num = s.substr(i, j - i);
                if (j < s.size() && (s[j] == 'i' || s[j] == 'j') && (j + 1 >= s.size() || !idChar((unsigned char)s[j + 1]))) { num += "i"; j++; }
                v.push_back({MTok::Num, num});
                i = j;
                continue;
            }
            if (c == '\'' ) {
                const MTok* pv = prevSignificant();
                bool transpose = pv && v.back().t != MTok::Space &&
                                 (pv->t == MTok::Id || pv->t == MTok::Num || (pv->t == MTok::Op && (pv->s == ")" || pv->s == "]" || pv->s == "}" || pv->s == "'" || pv->s == ".'")));
                if (transpose) { v.push_back({MTok::Op, "'"}); i++; continue; }
                std::string str;
                size_t j = i + 1;
                for (; j < s.size(); j++) {
                    if (s[j] == '\'') { if (j + 1 < s.size() && s[j + 1] == '\'') { str += '\''; j++; continue; } break; }
                    str += s[j];
                }
                v.push_back({MTok::Str, str});
                i = j + 1;
                continue;
            }
            if (c == '"') {
                std::string str;
                size_t j = i + 1;
                for (; j < s.size(); j++) {
                    if (s[j] == '"') { if (j + 1 < s.size() && s[j + 1] == '"') { str += '"'; j++; continue; } break; }
                    if (s[j] == '\\' && j + 1 < s.size()) { str += s[j]; str += s[j + 1]; j++; continue; }
                    str += s[j];
                }
                v.push_back({MTok::Str, str});
                i = j + 1;
                continue;
            }
            static const char* ops[] = {"...", ".^", ".*", "./", ".\\", ".'", "==", "~=", "!=", "<=", ">=", "&&", "||", nullptr};
            bool m = false;
            for (int k = 0; ops[k]; k++) {
                size_t n = std::char_traits<char>::length(ops[k]);
                if (s.compare(i, n, ops[k]) == 0) { v.push_back({MTok::Op, ops[k]}); i += n; m = true; break; }
            }
            if (m) continue;
            v.push_back({MTok::Op, std::string(1, (char)c)});
            i++;
        }
        return v;
    }

    static std::string quote(const std::string& s) {
        std::string o = "\"";
        for (char c : s) { if (c == '"') o += "\\\""; else o += c; }
        return o + "\"";
    }

    // ---------------------------------------------------------------- wyrażenia
    // Przekształca tokeny [a, b) w tekst Axiom.
    std::string expr(const std::vector<MTok>& t, size_t a, size_t b) {
        std::string o;
        for (size_t i = a; i < b; i++) {
            const MTok& k = t[i];
            if (k.t == MTok::Space) { o += " "; continue; }
            if (k.t == MTok::Num) { o += k.s; continue; }
            if (k.t == MTok::Str) { o += quote(k.s); continue; }
            if (k.t == MTok::Id) {
                size_t n = next(t, i + 1, b);
                if (k.s == "end") { o += "end"; continue; }
                if (k.s == "true" || k.s == "false") { o += k.s; continue; }
                if (n < b && t[n].t == MTok::Op && (t[n].s == "(" || t[n].s == "{")) {
                    bool cell = t[n].s == "{";
                    size_t close = match(t, n, b);
                    auto args = splitArgs(t, n + 1, close);
                    if ((vars.count(k.s) && !handles.count(k.s)) || cell) {   // indeksowanie: od 1 -> od 0
                        o += k.s + "[";
                        for (size_t q = 0; q < args.size(); q++) {
                            if (q) o += ", ";
                            o += indexArg(t, args[q].first, args[q].second);
                        }
                        o += "]";
                    } else {
                        o += fnName(k.s, t, args) + "(";
                        for (size_t q = 0; q < args.size(); q++) {
                            if (q) o += ", ";
                            o += fnArg(k.s, q, t, args[q].first, args[q].second);
                        }
                        o += ")";
                    }
                    i = close;
                    continue;
                }
                o += idName(k.s);
                continue;
            }
            // operatory
            const std::string& s = k.s;
            if (s == "[") { size_t close = match(t, i, b); o += matrixLit(t, i + 1, close); i = close; continue; }
            if (s == "{") { size_t close = match(t, i, b); o += cellLit(t, i + 1, close); i = close; continue; }
            if (s == "~=" ) { o += "!="; continue; }
            if (s == "~") { o += "not "; continue; }
            if (s == "!") { o += "not "; continue; }
            if (s == "&&") { o += "and"; continue; }
            if (s == "||") { o += "or"; continue; }
            if (s == ".'") { o += ".T"; continue; }
            if (s == ".\\") { warn("operator '.\\' (dzielenie lewostronne element po elemencie) zamieniony na b ./ a — sprawdź kolejność"); o += "./"; continue; }
            if (s == "&" || s == "|") { warn(std::string("operator '") + s + "' — w Axiom dla wartości logicznych użyj and / or, dla masek .* / max"); o += s == "&" ? "and" : "or"; continue; }
            if (s == "@") {   // uchwyt funkcji / funkcja anonimowa
                size_t n = next(t, i + 1, b);
                if (n < b && t[n].t == MTok::Op && t[n].s == "(") {
                    size_t close = match(t, n, b);
                    std::string params;
                    for (size_t q = n + 1; q < close; q++) if (t[q].t != MTok::Space) params += t[q].s == "," ? ", " : t[q].s;
                    for (auto& p : splitArgs(t, n + 1, close)) for (size_t q = p.first; q < p.second; q++) if (t[q].t == MTok::Id) vars.insert(t[q].s);
                    o += "(" + params + ") => ";
                    i = next(t, close + 1, b) - 1;   // bez podwójnej spacji po =>
                    continue;
                }
                if (n < b && t[n].t == MTok::Id) { o += idName(t[n].s); i = n; continue; }
            }
            o += s;
        }
        return o;
    }
    static size_t next(const std::vector<MTok>& t, size_t i, size_t b) { while (i < b && t[i].t == MTok::Space) i++; return i; }
    static size_t match(const std::vector<MTok>& t, size_t open, size_t b) {
        int d = 0;
        for (size_t i = open; i < b; i++) {
            if (t[i].t != MTok::Op) continue;
            const std::string& s = t[i].s;
            if (s == "(" || s == "[" || s == "{") d++;
            else if (s == ")" || s == "]" || s == "}") { if (--d == 0) return i; }
        }
        return b;
    }
    static std::vector<std::pair<size_t, size_t>> splitArgs(const std::vector<MTok>& t, size_t a, size_t b) {
        std::vector<std::pair<size_t, size_t>> r;
        int d = 0;
        size_t st = a;
        for (size_t i = a; i < b; i++) {
            if (t[i].t != MTok::Op) continue;
            const std::string& s = t[i].s;
            if (s == "(" || s == "[" || s == "{") d++;
            else if (s == ")" || s == "]" || s == "}") d--;
            else if (s == "," && d == 0) { r.push_back({st, i}); st = i + 1; }
        }
        bool any = false;
        for (size_t i = st; i < b; i++) if (t[i].t != MTok::Space) any = true;
        if (any || !r.empty()) r.push_back({st, b});
        return r;
    }
    static std::string trimS(std::string s) {
        while (!s.empty() && s.back() == ' ') s.pop_back();
        size_t p = s.find_first_not_of(' ');
        return p == std::string::npos ? "" : s.substr(p);
    }
    std::string idName(const std::string& s) {
        static const std::map<std::string, std::string> m = {{"Inf", "inf"}, {"inf", "inf"}, {"NaN", "nan"}, {"nan", "nan"}, {"pi", "pi"},
                                                             {"eps", "2.220446049250313e-16"}, {"disp", "disp"}, {"numel", "numel"}};
        auto it = m.find(s);
        return it == m.end() ? s : it->second;
    }
    std::string fnName(const std::string& s, const std::vector<MTok>&, const std::vector<std::pair<size_t, size_t>>&) {
        static const std::map<std::string, std::string> m = {{"num2str", "num2str"}, {"length", "length"}, {"isempty", "isempty"},
                                                             {"fprintf", "fprintf"}, {"sprintf", "sprintf"}, {"error", "error"},
                                                             {"strcmp", "strcmp"}, {"numel", "numel"}, {"zeros", "zeros"}, {"ones", "ones"}};
        if (s == "strcmp" || s == "strcmpi" || s == "cellfun" || s == "arrayfun" || s == "regexp" || s == "eval" || s == "feval" || s == "struct" ||
            s == "fieldnames" || s == "isfield" || s == "cell" || s == "containers")
            warn("funkcja '" + s + "' nie ma bezpośredniego odpowiednika — sprawdź wynik");
        auto it = m.find(s);
        return it == m.end() ? s : it->second;
    }
    // argumenty funkcji: size(A, 1) -> size(A, 0) itd. (wymiar od 0)
    std::string fnArg(const std::string& fn, size_t idx, const std::vector<MTok>& t, size_t a, size_t b) {
        std::string e = trimS(expr(t, a, b));
        if ((fn == "size" || fn == "sum" || fn == "mean" || fn == "max" || fn == "min" || fn == "cumsum" || fn == "prod" || fn == "std" || fn == "any" ||
             fn == "all" || fn == "median" || fn == "sort") && ((fn == "size" && idx == 1) || (fn != "size" && idx == 1 && (e == "1" || e == "2")))) {
            if (e == "1") return fn == "size" ? "0" : (fn == "max" || fn == "min" ? e : "axis = 0");
            if (e == "2") return fn == "size" ? "1" : (fn == "max" || fn == "min" ? e : "axis = 1");
        }
        return e;
    }
    // indeks z MATLAB-a (od 1, koniec włącznie) -> Axiom (od 0, koniec wycinka wyłącznie)
    std::string indexArg(const std::vector<MTok>& t, size_t a, size_t b) {
        std::string whole = trimS(expr(t, a, b));
        if (whole == ":") return ":";
        // maski / porównania: bez przesunięcia
        for (size_t i = a; i < b; i++)
            if (t[i].t == MTok::Op && (t[i].s == "<" || t[i].s == ">" || t[i].s == "==" || t[i].s == "~=" || t[i].s == "<=" || t[i].s == ">=" || t[i].s == "~"))
                return whole;
        // zakres a:b albo a:s:b (dwukropek na najwyższym poziomie)
        std::vector<size_t> colons;
        int d = 0;
        for (size_t i = a; i < b; i++) {
            if (t[i].t != MTok::Op) continue;
            if (t[i].s == "(" || t[i].s == "[" || t[i].s == "{") d++;
            else if (t[i].s == ")" || t[i].s == "]" || t[i].s == "}") d--;
            else if (t[i].s == ":" && d == 0) colons.push_back(i);
        }
        if (colons.empty()) {
            if (whole.find('[') == 0) { warn("indeks wektorem '" + whole + "' — odejmij 1 od każdego elementu (indeksy od 0)"); return whole; }
            return shift(whole, false);
        }
        std::string start = trimS(expr(t, a, colons[0]));
        std::string stop = trimS(expr(t, colons.back() + 1, b));
        if (colons.size() == 2) {
            std::string step = trimS(expr(t, colons[0] + 1, colons[1]));
            if (!step.empty() && step[0] == '-') warn("wycinek z ujemnym krokiem " + whole + " — sprawdź granice (koniec wycinka nie wchodzi)");
            return shift(start, false) + ":" + shift(stop, true) + ":" + step;
        }
        return shift(start, false) + ":" + shift(stop, true);
    }
    // pojedynczy indeks: e - 1 (end zostaje end); koniec wycinka: e (end -> pusty, end - k -> end - k + 1)
    static std::string shift(const std::string& e, bool stop) {
        if (e == "end") return stop ? "" : "end";
        bool num = !e.empty() && e.find_first_not_of("0123456789") == std::string::npos;
        if (num) return stop ? e : std::to_string(std::stoll(e) - 1);
        if (e.rfind("end", 0) == 0 && e.size() > 3 && (e[3] == '-' || e[3] == ' ')) {
            std::string rest = trimS(e.substr(3));
            if (rest.size() > 1 && rest[0] == '-') {
                std::string k = trimS(rest.substr(1));
                bool kn = !k.empty() && k.find_first_not_of("0123456789") == std::string::npos;
                if (stop) return kn ? (std::stoll(k) == 1 ? "end" : "end - " + std::to_string(std::stoll(k) - 1)) : e + " + 1";
                return e;
            }
        }
        if (stop) return e;
        // e + 1 -> e (częsty zapis A(i+1))
        if (e.size() > 4 && e.compare(e.size() - 4, 4, " + 1") == 0) return e.substr(0, e.size() - 4);
        if (e.size() > 2 && e.compare(e.size() - 2, 2, "+1") == 0) return e.substr(0, e.size() - 2);
        return e + " - 1";
    }

    // [1 2 3; 4 5 6] -> mat[1, 2, 3; 4, 5, 6]; [] -> []; ['ab' 'cd'] -> "ab" + "cd"
    std::string matrixLit(const std::vector<MTok>& t, size_t a, size_t b) {
        std::vector<std::vector<std::pair<size_t, size_t>>> rows(1);
        size_t st = a;
        int d = 0;
        auto pushEl = [&](size_t e) {
            bool any = false;
            for (size_t i = st; i < e; i++) if (t[i].t != MTok::Space) any = true;
            if (any) rows.back().push_back({st, e});
        };
        for (size_t i = a; i < b; i++) {
            const MTok& k = t[i];
            if (k.t == MTok::Op && (k.s == "(" || k.s == "[" || k.s == "{")) { d++; continue; }
            if (k.t == MTok::Op && (k.s == ")" || k.s == "]" || k.s == "}")) { d--; continue; }
            if (d) continue;
            if (k.t == MTok::Op && k.s == ",") { pushEl(i); st = i + 1; continue; }
            if (k.t == MTok::Op && k.s == ";") { pushEl(i); st = i + 1; rows.emplace_back(); continue; }
            if (k.t == MTok::Space) {
                // spacja rozdziela elementy, jeśli przed nią kończy się operand, a po niej zaczyna nowy
                size_t p = i; while (p > st && t[p - 1].t == MTok::Space) p--;
                size_t n = next(t, i, b);
                if (p == st || n >= b) continue;
                const MTok& L = t[p - 1];
                const MTok& R = t[n];
                bool endsOperand = L.t == MTok::Id || L.t == MTok::Num || L.t == MTok::Str || (L.t == MTok::Op && (L.s == ")" || L.s == "]" || L.s == "}" || L.s == "'" || L.s == ".'"));
                bool startsOperand = R.t == MTok::Id || R.t == MTok::Num || R.t == MTok::Str || (R.t == MTok::Op && (R.s == "(" || R.s == "[" || R.s == "{" || R.s == "@" || R.s == "~"));
                bool unary = R.t == MTok::Op && (R.s == "-" || R.s == "+") && n + 1 < b && t[n + 1].t != MTok::Space;
                if (endsOperand && (startsOperand || unary)) { pushEl(i); st = i + 1; }
            }
        }
        pushEl(b);
        while (!rows.empty() && rows.back().empty()) rows.pop_back();
        if (rows.empty()) return "[]";
        bool allStr = true;
        for (auto& r : rows) for (auto& e : r) { size_t q = next(t, e.first, e.second); if (!(q < e.second && t[q].t == MTok::Str && next(t, q + 1, e.second) == e.second)) allStr = false; }
        if (allStr && rows.size() == 1) {
            std::string o;
            for (size_t q = 0; q < rows[0].size(); q++) o += (q ? " + " : "") + trimS(expr(t, rows[0][q].first, rows[0][q].second));
            return rows[0].size() > 1 ? "(" + o + ")" : o;
        }
        std::string o = "mat[";
        for (size_t r = 0; r < rows.size(); r++) {
            if (r) o += "; ";
            for (size_t q = 0; q < rows[r].size(); q++) o += (q ? ", " : "") + trimS(expr(t, rows[r][q].first, rows[r][q].second));
        }
        return o + "]";
    }
    std::string cellLit(const std::vector<MTok>& t, size_t a, size_t b) {
        std::string inner = matrixLit(t, a, b);
        if (inner.rfind("mat[", 0) == 0) inner = "[" + inner.substr(4);
        if (inner.find(';') != std::string::npos) warn("tablica komórek z kilkoma wierszami — zamieniona na listę; sprawdź układ");
        for (auto& c : inner) if (c == ';') c = ',';
        if (inner.empty() || inner[0] != '[') inner = "[" + inner + "]";
        return inner;
    }

    // ---------------------------------------------------------------- instrukcje
    void open(const std::string& kind, const std::string& line) { emit(line); blocks.push_back(kind); indent++; }

    void endBlock() {
        if (blocks.empty()) { warn("'end' bez otwartego bloku"); return; }
        std::string k = blocks.back();
        blocks.pop_back();
        if (k == "function") {
            if (!outputs.empty()) emit(returnStmt());
            indent--;
            emit("}");
            inFunc = std::find(blocks.begin(), blocks.end(), "function") != blocks.end();   // funkcje zagnieżdżone
            vars.clear();
            handles.clear();
            outputs.clear();
            return;
        }
        if (k == "switch") { if (!switchFirst.back()) { indent--; emit("}"); } switchExpr.pop_back(); switchFirst.pop_back(); return; }
        indent--;
        emit("}");
    }
    std::string returnStmt() {
        if (outputs.empty()) return "return;";
        if (outputs.size() == 1) return "return " + outputs[0] + ";";
        std::string o = "return (";
        for (size_t i = 0; i < outputs.size(); i++) o += (i ? ", " : "") + outputs[i];
        return o + ");";
    }

    // jedna instrukcja (bez komentarza); silent = zakończona ';'
    void statement(const std::vector<MTok>& t, size_t a, size_t b, bool silent) {
        size_t f = next(t, a, b);
        if (f >= b) return;
        std::string kw = t[f].t == MTok::Id ? t[f].s : "";
        if (!inFunc && kw != "function") scriptCode = true;
        auto rest = [&]() { return trimS(expr(t, f + 1, b)); };
        if (kw == "function") { functionHeader(t, f + 1, b); return; }
        if (kw == "end" || kw == "endfunction" || kw == "endif" || kw == "endfor" || kw == "endwhile" || kw == "end_try_catch" || kw == "endswitch") { endBlock(); return; }
        if (kw == "if") { open("if", "if " + rest() + " {"); return; }
        if (kw == "elseif") { indent--; emit("} elif " + rest() + " {"); indent++; return; }
        if (kw == "else") { indent--; emit("} else {"); indent++; return; }
        if (kw == "while") { open("while", "while " + rest() + " {"); return; }
        if (kw == "for" || kw == "parfor") { forHeader(t, f + 1, b, kw == "parfor"); return; }
        if (kw == "switch") { switchExpr.push_back(rest()); switchFirst.push_back(true); blocks.push_back("switch"); return; }
        if (kw == "case" || kw == "otherwise") {
            if (switchExpr.empty()) { warn("'" + kw + "' poza switch"); return; }
            std::string cond;
            if (kw == "case") {
                size_t q = next(t, f + 1, b);
                if (q < b && t[q].t == MTok::Op && t[q].s == "{") {   // case {a, b}
                    size_t close = match(t, q, b);
                    cond = switchExpr.back() + " in " + cellLit(t, q + 1, close);
                } else cond = switchExpr.back() + " == " + rest();
            }
            if (switchFirst.back()) {
                switchFirst.back() = false;
                if (kw == "otherwise") { emit("if true {"); }
                else emit("if " + cond + " {");
                indent++;
            } else {
                indent--;
                emit(kw == "otherwise" ? "} else {" : "} elif " + cond + " {");
                indent++;
            }
            return;
        }
        if (kw == "try") { open("try", "try {"); return; }
        if (kw == "catch") {
            size_t q = next(t, f + 1, b);
            std::string name = q < b && t[q].t == MTok::Id ? t[q].s : "";
            if (!name.empty()) vars.insert(name);
            indent--;
            emit(name.empty() ? "} except Exception {" : "} except Exception as " + name + " {");
            indent++;
            if (!name.empty()) warn("catch " + name + ": w Axiom komunikat to str(" + name + "), nie " + name + ".message");
            return;
        }
        if (kw == "return") { emit(returnStmt()); return; }
        if (kw == "break" || kw == "continue") { emit(kw + ";"); return; }
        if (kw == "global" || kw == "persistent") {
            std::string names;
            for (size_t q = f + 1; q < b; q++) if (t[q].t == MTok::Id) { names += (names.empty() ? "" : ", ") + t[q].s; vars.insert(t[q].s); }
            if (kw == "persistent") warn("persistent " + names + " — brak odpowiednika; użyj zmiennej modułu albo pola klasy");
            emit("global " + names + ";");
            return;
        }
        if (kw == "clc" || kw == "clear" || kw == "close" || kw == "format" || kw == "clearvars" || kw == "hold" || kw == "figure") {
            if (kw == "figure" || kw == "hold") emit("# " + trimS(expr(t, f, b)) + "  (wykresy: import wykres as plt)");
            else emit("# " + trimS(expr(t, f, b)));
            return;
        }
        // przypisanie: lhs = rhs (znak '=' na najwyższym poziomie, nie '==')
        int d = 0;
        size_t eq = b;
        for (size_t i = f; i < b; i++) {
            if (t[i].t != MTok::Op) continue;
            const std::string& s = t[i].s;
            if (s == "(" || s == "[" || s == "{") d++;
            else if (s == ")" || s == "]" || s == "}") d--;
            else if (s == "=" && d == 0) { eq = i; break; }
        }
        if (eq < b) {
            std::string rhs = trimS(expr(t, eq + 1, b));
            std::string lhs;
            size_t l0 = next(t, f, eq);
            std::vector<std::string> names;
            if (t[l0].t == MTok::Op && t[l0].s == "[") {   // [a, b] = f(...)
                size_t close = match(t, l0, eq);
                for (size_t q = l0 + 1; q < close; q++) if (t[q].t == MTok::Id) names.push_back(t[q].s);
                else if (t[q].t == MTok::Op && t[q].s == "~") names.push_back("_");
                multiOutput(t, eq + 1, b, names, rhs);
                if (names.size() == 1) lhs = names[0];
                else {
                    lhs = "(";
                    for (size_t q = 0; q < names.size(); q++) lhs += (q ? ", " : "") + names[q];
                    lhs += ")";
                }
            } else {
                if (t[l0].t == MTok::Id) {
                    size_t n2 = next(t, l0 + 1, eq);
                    bool indexed = n2 < eq && t[n2].t == MTok::Op && (t[n2].s == "(" || t[n2].s == "{");
                    if (indexed && !vars.count(t[l0].s)) warn("przypisanie do elementu nowej zmiennej '" + t[l0].s + "' — w Axiom utwórz ją najpierw (np. zeros(...))");
                    names.push_back(t[l0].s);
                    vars.insert(t[l0].s);
                    if (n2 < eq && t[n2].t == MTok::Op && t[n2].s == ".") warn("pole struktury '" + trimS(expr(t, l0, eq)) + "' — w Axiom użyj słownika albo klasy/rekordu");
                }
                lhs = trimS(expr(t, l0, eq));
            }
            for (auto& n : names) vars.insert(n);
            // f = @(x) ... / f = @sin: dalsze f(...) to wywołanie, nie indeksowanie
            if (names.size() == 1) {
                size_t r0 = next(t, eq + 1, b);
                if (r0 < b && t[r0].t == MTok::Op && t[r0].s == "@") handles.insert(names[0]);
                else handles.erase(names[0]);
            } else for (auto& n : names) handles.erase(n);
            emit(lhs + " = " + rhs + ";");
            if (!silent) for (auto& n : names) if (n != "_") emit("print(\"" + n + " =\", " + n + ");");
            return;
        }
        std::string e = trimS(expr(t, f, b));
        bool call = t[f].t == MTok::Id && !vars.count(t[f].s);
        // polecenie w stylu "hold on" / "axis equal" (słowa po nazwie funkcji bez nawiasów)
        if (call && next(t, f + 1, b) < b && t[next(t, f + 1, b)].t == MTok::Id) {
            std::string args;
            for (size_t q = f + 1; q < b; q++) if (t[q].t == MTok::Id) args += (args.empty() ? "" : ", ") + quote(t[q].s);
            emit(t[f].s + "(" + args + ");");
            warn("składnia poleceń '" + trimS(expr(t, f, b)) + "' zamieniona na wywołanie z tekstami");
            return;
        }
        if (!silent && !call) emit("print(" + e + ");");
        else emit(e + ";");
    }

    // [m, i] = max(v) -> (m, i) = (max(v), argmax(v) + 1); [~, i] = max(v) / [m] = ... -> jedna zmienna.
    // Indeks + 1, bo konwerter traktuje zmienne-indeksy jak w MATLAB-ie (v(i) -> v[i - 1]).
    void multiOutput(const std::vector<MTok>& t, size_t a, size_t b, std::vector<std::string>& names, std::string& rhs) {
        size_t f = next(t, a, b);
        std::string fn = f < b && t[f].t == MTok::Id ? t[f].s : "";
        size_t p = fn.empty() ? b : next(t, f + 1, b);
        bool wholeCall = p < b && t[p].t == MTok::Op && t[p].s == "(" && next(t, match(t, p, b) + 1, b) >= b && !vars.count(fn);
        if (!wholeCall) {
            if (names.size() > 1) warn("przypisanie do kilku zmiennych — prawa strona musi zwracać krotkę o " + std::to_string(names.size()) + " elementach");
            return;
        }
        size_t nargs = splitArgs(t, p + 1, match(t, p, b)).size();
        if ((fn == "max" || fn == "min") && names.size() == 2) {
            if (nargs > 1) warn("[" + names[0] + ", " + names[1] + "] = " + fn + "(...) z kilkoma argumentami — sprawdź oś i indeksy");
            std::string idx = "arg" + rhs + " + 1";
            if (names[0] == "_") { names.erase(names.begin()); rhs = idx; }
            else if (names[1] == "_") names.pop_back();
            else rhs = "(" + rhs + ", " + idx + ")";
            return;
        }
        if (fn == "size" && names.size() >= 2 && nargs == 1) return;   // size(A) zwraca krotkę (wiersze, kolumny)
        if (names.size() == 1 || userFns.count(fn)) return;   // własna funkcja: konwerter sam robi return (a, b)
        if (fn == "sort") warn("[" + names[0] + ", " + names[1] + "] = sort(...) — Axiom nie ma argsort; indeksy trzeba policzyć osobno");
        else if (fn != "size") warn("funkcja '" + fn + "' z kilkoma wyjściami — w Axiom sprawdź, czy zwraca krotkę");
    }

    void functionHeader(const std::vector<MTok>& t, size_t a, size_t b) {
        // function [o1, o2] = nazwa(a, b)  |  function o = nazwa(a)  |  function nazwa(a)
        if (!blocks.empty() && blocks.back() == "function" && implicitEnd) endBlock();
        vars.clear();
        handles.clear();
        outputs.clear();
        size_t eq = b;
        for (size_t i = a; i < b; i++) if (t[i].t == MTok::Op && t[i].s == "=") { eq = i; break; }
        size_t nameAt = a;
        if (eq < b) {
            for (size_t i = a; i < eq; i++) if (t[i].t == MTok::Id) outputs.push_back(t[i].s);
            nameAt = eq + 1;
        }
        nameAt = next(t, nameAt, b);
        std::string name = nameAt < b ? t[nameAt].s : "f";
        std::string params;
        size_t p = next(t, nameAt + 1, b);
        if (p < b && t[p].t == MTok::Op && t[p].s == "(") {
            size_t close = match(t, p, b);
            for (size_t i = p + 1; i < close; i++) {
                if (t[i].t == MTok::Id) {
                    if (t[i].s == "varargin") { params += (params.empty() ? "" : ", ") + std::string("*varargin"); warn("varargin -> *varargin (krotka, indeksy od 0)"); }
                    else params += (params.empty() ? "" : ", ") + t[i].s;
                    vars.insert(t[i].s);
                } else if (t[i].t == MTok::Op && t[i].s == "~") params += (params.empty() ? "" : ", ") + std::string("_");
            }
        }
        for (auto& o : outputs) vars.insert(o);
        if (outputs.size() > 1) warn("funkcja '" + name + "' zwraca kilka wartości — w Axiom krotkę: (a, b) = " + name + "(...)");
        if (!inFunc && !funcs.empty()) funcs += "\n";
        if (!inFunc && scriptCode && !movedNote) {
            movedNote = true;
            warn("funkcje lokalne skryptu przeniesione na początek pliku (w Axiom definicja musi być przed wywołaniem)");
        }
        inFunc = true;
        open("function", "fun " + name + "(" + params + ") {");
        for (auto& o : outputs) if (o != "varargout") { /* wyjście bez wartości początkowej */ }
    }

    void forHeader(const std::vector<MTok>& t, size_t a, size_t b, bool par) {
        size_t eq = b;
        for (size_t i = a; i < b; i++) if (t[i].t == MTok::Op && t[i].s == "=") { eq = i; break; }
        size_t v = next(t, a, b);
        if (eq >= b || t[v].t != MTok::Id) { warn("nierozpoznana pętla for"); open("for", "for " + trimS(expr(t, a, b)) + " {"); return; }
        std::string var = t[v].s;
        vars.insert(var);
        std::vector<size_t> colons;
        int d = 0;
        for (size_t i = eq + 1; i < b; i++) {
            if (t[i].t != MTok::Op) continue;
            if (t[i].s == "(" || t[i].s == "[" || t[i].s == "{") d++;
            else if (t[i].s == ")" || t[i].s == "]" || t[i].s == "}") d--;
            else if (t[i].s == ":" && d == 0) colons.push_back(i);
        }
        std::string head = par ? "parallel for " : "for ";
        if (colons.size() == 1) {
            open("for", head + var + " in " + trimS(expr(t, eq + 1, colons[0])) + " to " + trimS(expr(t, colons[0] + 1, b)) + " {");
        } else if (colons.size() == 2) {
            open("for", head + var + " in " + trimS(expr(t, eq + 1, colons[0])) + " to " + trimS(expr(t, colons[1] + 1, b)) + " step " +
                            trimS(expr(t, colons[0] + 1, colons[1])) + " {");
        } else {
            open("for", head + var + " in " + trimS(expr(t, eq + 1, b)) + " {");
            warn("for po macierzy: w MATLAB-ie iteruje po kolumnach, w Axiom po elementach wektora / wierszach macierzy");
        }
        if (colons.size() >= 1) {
            std::string start = trimS(expr(t, eq + 1, colons[0]));
            if (start == "1") warn("pętla od 1: jeśli '" + var + "' służy jako indeks, użyj 0 to n - 1 (indeksy od 0) — indeksy " + var + " w [ ] przesunięto o -1");
        }
    }

    bool implicitEnd = false;   // pliki z funkcjami bez 'end'
    bool movedNote = false;
    bool scriptCode = false;    // skrypt ma kod poza funkcjami

    // dzieli linię na instrukcje (',' i ';' na najwyższym poziomie poza [ ] i { })
    void line(const std::string& code) {
        auto t = lex(code);
        size_t st = 0;
        int d = 0;
        bool afterKw = false;
        for (size_t i = 0; i <= t.size(); i++) {
            bool endHere = i == t.size();
            bool semi = false;
            if (!endHere && t[i].t == MTok::Op) {
                const std::string& s = t[i].s;
                if (s == "(" || s == "[" || s == "{") d++;
                else if (s == ")" || s == "]" || s == "}") d--;
                else if (d == 0 && (s == ";" || s == ",")) { endHere = true; semi = s == ";"; }
            }
            (void)afterKw;
            if (!endHere) continue;
            statement(t, st, i, semi || headerKeyword(t, st, i));
            st = i + 1;
        }
    }
    bool headerKeyword(const std::vector<MTok>& t, size_t a, size_t b) {
        size_t f = next(t, a, b);
        if (f >= b || t[f].t != MTok::Id) return false;
        static const std::set<std::string> k = {"if", "elseif", "else", "for", "parfor", "while", "switch", "case", "otherwise", "try", "catch", "end",
                                                "function", "return", "break", "continue", "global", "persistent"};
        return k.count(t[f].s) > 0;
    }
};

// usuwa komentarz % (poza tekstami); zwraca kod i komentarz
std::pair<std::string, std::string> splitComment(const std::string& s) {
    bool inS = false, inD = false;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (inD) { if (c == '"') inD = false; continue; }
        if (inS) { if (c == '\'') inS = false; continue; }
        if (c == '"') { inD = true; continue; }
        if (c == '\'') {
            size_t p = i;
            while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) p--;
            bool transpose = p == i && p > 0 && (idChar((unsigned char)s[p - 1]) || s[p - 1] == ')' || s[p - 1] == ']' || s[p - 1] == '}' || s[p - 1] == '\'' || s[p - 1] == '.');
            if (!transpose) inS = true;
            continue;
        }
        if (c == '%' || c == '#') return {s.substr(0, i), s.substr(i + 1)};
    }
    return {s, ""};
}

} // namespace

std::string migrateMatlab(const std::string& src, std::vector<std::string>& report) {
    MConv m{report};
    std::vector<std::string> lines;
    size_t st = 0;
    while (st <= src.size()) {
        size_t e = src.find('\n', st);
        std::string l = src.substr(st, e == std::string::npos ? std::string::npos : e - st);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(l);
        if (e == std::string::npos) break;
        st = e + 1;
    }
    // pliki z funkcjami bez 'end': liczba 'end' mniejsza niż bloków
    int opens = 0, ends = 0, functions = 0;
    for (auto& l : lines) {
        std::string code = splitComment(l).first;
        auto t = m.lex(code);
        for (size_t i = 0; i < t.size(); i++) {
            if (t[i].t != MTok::Id) continue;
            const std::string& w = t[i].s;
            bool inIndex = false;
            int d = 0;
            for (size_t k = 0; k < i; k++) if (t[k].t == MTok::Op) { if (t[k].s == "(" || t[k].s == "[" || t[k].s == "{") d++; else if (t[k].s == ")" || t[k].s == "]" || t[k].s == "}") d--; }
            inIndex = d > 0;
            if (inIndex) continue;
            if (w == "function") {
                opens++;
                functions++;
                size_t nameAt = i + 1, eqAt = t.size();
                for (size_t k = i + 1; k < t.size(); k++) if (t[k].t == MTok::Op && t[k].s == "=") { eqAt = k; break; }
                if (eqAt < t.size()) nameAt = eqAt + 1;
                nameAt = MConv::next(t, nameAt, t.size());
                if (nameAt < t.size() && t[nameAt].t == MTok::Id) m.userFns.insert(t[nameAt].s);
            }
            else if (w == "if" || w == "for" || w == "parfor" || w == "while" || w == "switch" || w == "try") opens++;
            else if (w == "end" || w == "endfunction" || w == "endif" || w == "endfor" || w == "endwhile" || w == "endswitch" || w == "end_try_catch") ends++;
        }
    }
    m.implicitEnd = functions > 0 && ends < opens;
    bool blockComment = false;
    std::string pending;   // łączenie linii z '...'
    for (size_t i = 0; i < lines.size(); i++) {
        m.lineNo = (int)i + 1;
        std::string l = lines[i];
        std::string tl = MConv::trimS(l);
        if (tl == "%{") { blockComment = true; m.emit("/*"); continue; }
        if (tl == "%}") { blockComment = false; m.emit("*/"); continue; }
        if (blockComment) { m.emit(l); continue; }
        auto [code, comment] = splitComment(l);
        size_t cont = code.find("...");
        if (cont != std::string::npos) { pending += code.substr(0, cont) + " "; continue; }
        code = pending + code;
        pending.clear();
        if (MConv::trimS(code).empty()) {
            if (!comment.empty()) m.emit("#" + comment);
            else m.cur() += "\n";
            continue;
        }
        // instrukcja może przełączyć cel (nagłówek / koniec funkcji): komentarz idzie tam, gdzie przybył kod
        size_t outBefore = m.out.size(), funcsBefore = m.funcs.size();
        m.line(code);
        std::string* target = m.funcs.size() > funcsBefore ? &m.funcs : &m.out;
        size_t before = target == &m.funcs ? funcsBefore : outBefore;
        if (!comment.empty() && target->size() > before && target->back() == '\n') {
            target->pop_back();
            *target += "   #" + comment + "\n";
        }
    }
    while (!m.blocks.empty()) {
        if (m.blocks.back() != "function") m.warn("niezamknięty blok '" + m.blocks.back() + "'");
        m.endBlock();
    }
    if (m.funcs.empty()) return m.out;
    // funkcje przed kodem skryptu, ale po komentarzu otwierającym plik
    size_t pos = 0;
    while (pos < m.out.size()) {
        size_t e = m.out.find('\n', pos);
        if (e == std::string::npos) e = m.out.size();
        std::string ln = MConv::trimS(m.out.substr(pos, e - pos));
        if (!ln.empty() && ln[0] != '#') break;
        pos = e + 1;
    }
    pos = std::min(pos, m.out.size());
    std::string script = m.out.substr(pos);
    return m.out.substr(0, pos) + m.funcs + (script.find_first_not_of(" \n") == std::string::npos ? "" : "\n" + script);
}

} // namespace ax
