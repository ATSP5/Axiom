// Axiom — narzędzia wiersza poleceń: axfmt (axiom fmt), axdoc (axiom doc), konwerter z Pythona (axiom migrate).
#pragma once
#include <string>
#include <vector>
#include <cctype>

namespace ax {

bool readAllFile(const std::string& path, std::string& out);
bool writeAllFile(const std::string& path, const std::string& data);

// Pliki .ax z podanych ścieżek (katalogi przeszukiwane rekurencyjnie). onlyTests: tylko test_*.ax
// albo pliki zawierające bloki `test "..."`.
std::vector<std::string> collectAxFiles(const std::vector<std::string>& paths, bool onlyTests);

std::string formatSource(const std::string& src);                       // axfmt
std::string generateDoc(const std::string& src, const std::string& name); // axdoc
std::string migratePython(const std::string& src, std::vector<std::string>& report);

int toolFmt(const std::vector<std::string>& args);
int toolDoc(const std::vector<std::string>& args);
int toolMigrate(const std::vector<std::string>& args);
std::string migrateMatlab(const std::string& src, std::vector<std::string>& report);   // mconv.cpp: .m -> .ax
int runLanguageServer();   // axiom lsp (lsp.cpp)
int toolLint(const std::vector<std::string>& args);   // axiom lint (lint.cpp)
struct LintMsg { int line, col; std::string code, msg; };   // kolumna liczona w znakach (od 1)
std::vector<LintMsg> lintSource(const std::string& src, const std::string& file);   // rzuca SyntaxError

// A' (transpozycja) — apostrof tuż po nazwie, liczbie, ')' ']' albo innym apostrofie-transpozycji
// nie zaczyna tekstu. Wyjątek: prefiksy literałów (f'..', b'..', r'..', rb'..').
inline bool axIsTransposeQuote(const std::string& s, size_t i) {
    if (i == 0 || s[i] != '\'') return false;
    char p = s[i - 1];
    if (p == ')' || p == ']') return true;
    if (p == '\'') return i >= 2 && axIsTransposeQuote(s, i - 1);
    if (!(std::isalnum((unsigned char)p) || p == '_')) return false;
    size_t b = i;
    while (b > 0 && (std::isalnum((unsigned char)s[b - 1]) || s[b - 1] == '_')) b--;
    std::string w = s.substr(b, i - b);
    if (w.size() <= 3 && w.find_first_not_of("fFrRbB") == std::string::npos) return false;   // prefiks literału
    return true;
}

// postać skompilowana modułu (axc.cpp)
struct Node;
bool isCompiledAst(const std::string& s);
std::string serializeAst(Node* prog);
Node* deserializeAst(const std::string& blob, const std::string& file);
Node* loadProgram(const std::string& src, const std::string& file, bool lenientEnd = false);

// axiom build (bundle.cpp)
struct Interp;
int toolBuild(Interp& I, const std::vector<std::string>& args, const std::string& selfExe);
bool loadEmbedded(const std::string& exePath);
bool embeddedFile(const std::string& path, std::string& out);
bool embeddedNative(const std::string& baseName, std::string& out);   // skompilowany kod @jit dołączony do programu / biblioteki

// kompilator systemowy i kod natywny (jit.cpp)
struct CxxTool;
const CxxTool& cxxTool();
bool cxxAvailable(std::string* why = nullptr);
int runTool(const std::string& commandLine, const std::string& logPath);
const char* nativeLibExt();
std::string jitCacheDir(Interp& I);
void* loadNativeLibrary(const std::string& path);
void* nativeSymbol(void* lib, const std::string& name);
bool compileNative(Interp& I, const std::string& src, bool fast, std::string& libPath, std::string& err);

} // namespace ax
