// Axiom — kontrola przed uruchomieniem: własność (mut / move), zależności funkcji (needs), dyrektywy GPU.
#pragma once
#include "ast.h"
#include <functional>
#include <string>
#include <vector>

namespace ax {

enum class CheckKind : uint8_t { Gpu, Ownership, Needs };

struct CheckIssue {
    CheckKind kind;
    int line, col;
    std::string msg;
    FuncDecl* fn = nullptr;   // axiom check --fix: funkcja, której brakuje zależności `needs`
    uint8_t needs = 0;
    Param* param = nullptr;   // axiom check --fix: parametr, który powinien być `mut`
};

struct CheckOptions {
    uint8_t topNeeds = NEED_ALL;                            // zależności dozwolone w kodzie poza funkcjami (exec w funkcji: jej własne)
    std::function<const FuncDecl*(int name)> outer;         // REPL / exec: funkcje zdefiniowane wcześniej
};

const char* checkKindName(CheckKind k);
std::vector<CheckIssue> checkProgram(Node* prog, const std::string& file, const CheckOptions& opt = {});
void enforceChecks(Node* prog, const std::string& file, const CheckOptions& opt = {});   // rzuca SyntaxError

// zależności funkcji modułu natywnego, np. ("os", "remove") -> NEED_FS
uint8_t nativeNeeds(const std::string& module, const std::string& name);

// źródło modułu Axiom dla instrukcji import (ustawia main.cpp na podstawie Interp::findModule)
using ModuleFinder = std::function<bool(const std::string& dotted, int level, const std::string& fromFile, std::string& path, std::string& src)>;
extern ModuleFinder g_findModule;

void clearCheckCache();        // serwer LSP: importowane pliki mogły się zmienić

int addMissingMarks(std::string& src, const std::string& file);   // dopisuje `needs` i `mut`; zwraca liczbę zmian, rzuca SyntaxError
int toolCheck(const std::vector<std::string>& args);   // axiom check [--fix] <plik.ax|katalog...>
int toolNeeds(const std::vector<std::string>& args);   // axiom needs <plik.ax|katalog...>

} // namespace ax
