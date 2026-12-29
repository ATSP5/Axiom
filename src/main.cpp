// Axiom — punkt wejścia: CLI, REPL.
#include "interp.h"
#include "check.h"
#include "parser.h"
#include "tools.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace ax {

#ifdef _WIN32
static std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}
std::FILE* openFileUtf8(const std::string& path, const char* mode) {
    return _wfopen(widen(path).c_str(), widen(mode).c_str());
}
#else
std::FILE* openFileUtf8(const std::string& path, const char* mode) { return std::fopen(path.c_str(), mode); }
#endif

bool readAllFile(const std::string& path, std::string& out) {
    std::FILE* f = openFileUtf8(path, "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF) out.erase(0, 3);
    return true;
}

bool writeAllFile(const std::string& path, const std::string& data) {
    std::FILE* f = openFileUtf8(path, "wb");
    if (!f) return false;
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    return true;
}

} // namespace ax

using namespace ax;

static const char* kVersion = "Axiom 0.3.1 (etap 1: Axiom Core — interpreter)";

static void usage() {
    if (langEnglish()) {
        std::printf(
            "%s\n\n"
            "Usage:\n"
            "  axiom                         interactive console (REPL)\n"
            "  axiom <file.ax> [arg...]      run a script\n"
            "  axiom run <file.ax> [arg...]\n"
            "  axiom check [--fix] <file|dir...>  check syntax, ownership and dependencies (--fix: add missing needs / mut)\n"
            "  axiom needs <file|dir...>     list what each function needs: network, database, files...\n"
            "  axiom test [file|dir...]      run test \"name\" { ... } blocks (--filter TEXT, --junit report.xml)\n"
            "                                property tests, test \"name\" (x: int) { ... }: --trials N, --seed N|random\n"
            "  axiom fmt [--check] <file...> format source code (axfmt)\n"
            "  axiom doc <file.ax> [-o out]  generate Markdown documentation from ## comments (axdoc)\n"
            "  axiom migrate <file.py> [-o out.ax]  convert Python to Axiom (with a report of manual fixes)\n"
            "  axiom tokens <file.ax>        print tokens (lexer diagnostics)\n"
            "  axiom build <file.ax> [-o out.exe]  standalone executable (--lib: compiled module .axc)\n"
            "  axiom prof [--top N] <file.ax>  run with the profiler (function times and call counts)\n"
            "  axiom lint [--fix] <file|dir...>  warnings about common mistakes (with fixes)\n"
            "  axiom new NAME | axiom init   create a project (axiom.toml, src/main.ax, tests/)\n"
            "  axiom add NAME --path DIR | --git URL [--tag T]   add a dependency; axiom remove NAME\n"
            "  axiom install | update [NAME] | deps   install / update / list dependencies (axiom.lock)\n"
            "  axiom --version\n\n"
            "Options: --lang=en|pl (message language, also AXIOM_LANG).\n"
            "AXIOM_PATH: extra module directories (separated by ';').\n", "Axiom 0.3.1 (stage 1: Axiom Core — interpreter)");
        return;
    }
    std::printf(
        "%s\n\n"
        "Użycie:\n"
        "  axiom                         interaktywna konsola (REPL)\n"
        "  axiom <plik.ax> [arg...]      uruchom skrypt\n"
        "  axiom run <plik.ax> [arg...]\n"
        "  axiom check [--fix] <plik|katalog...>  sprawdź składnię, własność i zależności (--fix: dopisz brakujące needs / mut)\n"
        "  axiom needs <plik|katalog...> wypisz zależności funkcji: sieć, baza danych, pliki...\n"
        "  axiom test [plik|katalog...]  uruchom bloki test \"nazwa\" { ... } (--filter TEKST, --junit raport.xml)\n"
        "                                testy własności, test \"nazwa\" (x: int) { ... }: --trials N, --seed N|random\n"
        "  axiom fmt [--check] <plik...> sformatuj kod źródłowy (axfmt)\n"
        "  axiom doc <plik.ax> [-o wyj]  dokumentacja Markdown z komentarzy ## (axdoc)\n"
        "  axiom migrate <plik.py> [-o wyj.ax]  konwersja z Pythona (z raportem miejsc do poprawy)\n"
        "  axiom tokens <plik.ax>        wypisz tokeny (diagnostyka leksera)\n"
        "  axiom build <plik.ax> [-o wyj.exe]  samodzielny program (--lib: skompilowany moduł .axc)\n"
        "  axiom prof [--top N] <plik.ax>  uruchom z profilerem (czasy i liczba wywołań funkcji)\n"
        "  axiom lint [--fix] <plik|katalog...>  ostrzeżenia o typowych błędach (z poprawkami)\n"
        "  axiom new NAZWA | axiom init  utwórz projekt (axiom.toml, src/main.ax, tests/)\n"
        "  axiom add NAZWA --path KATALOG | --git URL [--tag T]   dodaj zależność; axiom remove NAZWA\n"
        "  axiom install | update [NAZWA] | deps   instalacja / aktualizacja / lista zależności (axiom.lock)\n"
        "  axiom --version\n\n"
        "Opcje: --lang=pl|en (język komunikatów, także AXIOM_LANG).\n"
        "Zmienna AXIOM_PATH: dodatkowe katalogi modułów (oddzielone ';').\n", kVersion);
}

static void addSearchPaths(Interp& I, const std::string& exeDir) {
    if (const char* p = std::getenv("AXIOM_PATH")) {
        std::string s = p;
        size_t start = 0;
        for (;;) {
            size_t e = s.find(';', start);
            std::string part = s.substr(start, e == std::string::npos ? std::string::npos : e - start);
            if (!part.empty()) I.searchPaths.push_back(part);
            if (e == std::string::npos) break;
            start = e + 1;
        }
    }
    if (!exeDir.empty()) {
        I.searchPaths.push_back(exeDir + "/../lib");
        I.searchPaths.push_back(exeDir + "/lib");
    }
}

// Liczy niezamknięte nawiasy (z pominięciem tekstów i komentarzy) — REPL czeka na resztę.
static int openDepth(const std::string& s) {
    int depth = 0;
    for (size_t i = 0; i < s.size(); i++) {
        char c = s[i];
        if (c == '#') { while (i < s.size() && s[i] != '\n') i++; continue; }
        if (c == '"' || c == '\'') {
            bool triple = i + 2 < s.size() && s[i + 1] == c && s[i + 2] == c;
            if (triple) {
                size_t e = s.find(std::string(3, c), i + 3);
                if (e == std::string::npos) return depth + 1;
                i = e + 2;
            } else {
                i++;
                while (i < s.size() && s[i] != c && s[i] != '\n') { if (s[i] == '\\') i++; i++; }
            }
            continue;
        }
        if (c == '(' || c == '[' || c == '{') depth++;
        else if (c == ')' || c == ']' || c == '}') depth--;
    }
    return depth;
}

// ======================================================================= edytor linii REPL
// Historia (strzałki góra/dół, zapis w ~/.axiom_history), poruszanie kursorem (lewo/prawo, Home/End,
// Ctrl+A/E), usuwanie (Backspace/Delete, Ctrl+U/K), podpowiedzi Tab. Bez konsoli (potok) — zwykłe czytanie.
namespace {

using Completer = std::function<std::vector<std::string>(const std::string& line, size_t cursor, size_t& start)>;

enum class Key { None, Char, Enter, Backspace, Delete, Left, Right, Up, Down, Home, End, Tab, CtrlC, CtrlD, CtrlU, CtrlK, CtrlL, CtrlW };

struct LineEditor {
    std::vector<std::string> history;
    std::string historyFile;
    Completer complete;
    bool interactive = false;
#ifdef _WIN32
    HANDLE hin = nullptr, hout = nullptr;
    DWORD oldIn = 0, oldOut = 0;
#else
    termios oldTio{};
#endif

    LineEditor() {
#ifdef _WIN32
        hin = GetStdHandle(STD_INPUT_HANDLE);
        hout = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD m;
        interactive = GetConsoleMode(hin, &m) && GetConsoleMode(hout, &oldOut);
        if (interactive) {
            oldIn = m;
            SetConsoleMode(hout, oldOut | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT);
        }
        const char* home = std::getenv("USERPROFILE");
#else
        interactive = isatty(0) && isatty(1);
        const char* home = std::getenv("HOME");
#endif
        if (home) historyFile = std::string(home) + "/.axiom_history";
        loadHistory();
    }
    ~LineEditor() {
#ifdef _WIN32
        if (interactive) SetConsoleMode(hout, oldOut);
#endif
    }

    void loadHistory() {
        std::string data;
        if (historyFile.empty() || !readAllFile(historyFile, data)) return;
        std::string cur;
        for (char c : data) {
            if (c == '\n') { if (!cur.empty()) history.push_back(unescape(cur)); cur.clear(); }
            else if (c != '\r') cur += c;
        }
        if (history.size() > 1000) history.erase(history.begin(), history.end() - 1000);
    }
    static std::string escape(const std::string& s) {   // wpis wieloliniowy w jednej linii pliku
        std::string o;
        for (char c : s) { if (c == '\\') o += "\\\\"; else if (c == '\n') o += "\\n"; else o += c; }
        return o;
    }
    static std::string unescape(const std::string& s) {
        std::string o;
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == '\\' && i + 1 < s.size()) { o += s[i + 1] == 'n' ? '\n' : s[i + 1]; i++; }
            else o += s[i];
        }
        return o;
    }
    void addHistory(const std::string& entry) {
        if (!interactive) return;   // wejście z potoku / pliku nie trafia do historii
        std::string e = entry;
        while (!e.empty() && (e.back() == '\n' || e.back() == ' ')) e.pop_back();
        if (e.empty() || (!history.empty() && history.back() == e)) return;
        history.push_back(e);
        if (historyFile.empty()) return;
        if (std::FILE* f = openFileUtf8(historyFile, "ab")) {
            std::string line = escape(e) + "\n";
            std::fwrite(line.data(), 1, line.size(), f);
            std::fclose(f);
        }
    }

    // ---- surowe wejście
    void rawOn() {
#ifdef _WIN32
        SetConsoleMode(hin, ENABLE_WINDOW_INPUT);
#else
        tcgetattr(0, &oldTio);
        termios raw = oldTio;
        raw.c_lflag &= ~(ICANON | ECHO | ISIG);
        raw.c_iflag &= ~(IXON | ICRNL);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(0, TCSAFLUSH, &raw);
#endif
    }
    void rawOff() {
#ifdef _WIN32
        SetConsoleMode(hin, oldIn);
#else
        tcsetattr(0, TCSAFLUSH, &oldTio);
#endif
    }

    Key readKey(uint32_t& cp) {
#ifdef _WIN32
        static uint16_t pendingHigh = 0;
        for (;;) {
            INPUT_RECORD rec;
            DWORD n = 0;
            if (!ReadConsoleInputW(hin, &rec, 1, &n) || n == 0) return Key::CtrlD;
            if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown) continue;
            auto& k = rec.Event.KeyEvent;
            bool ctrl = (k.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
            switch (k.wVirtualKeyCode) {
                case VK_RETURN: return Key::Enter;
                case VK_BACK: return Key::Backspace;
                case VK_DELETE: return Key::Delete;
                case VK_LEFT: return Key::Left;
                case VK_RIGHT: return Key::Right;
                case VK_UP: return Key::Up;
                case VK_DOWN: return Key::Down;
                case VK_HOME: return Key::Home;
                case VK_END: return Key::End;
                case VK_TAB: return Key::Tab;
                default: break;
            }
            wchar_t ch = k.uChar.UnicodeChar;
            if (ctrl) {
                switch (ch) {
                    case 3: return Key::CtrlC;
                    case 4: case 26: return Key::CtrlD;
                    case 1: return Key::Home;
                    case 5: return Key::End;
                    case 21: return Key::CtrlU;
                    case 11: return Key::CtrlK;
                    case 12: return Key::CtrlL;
                    case 23: return Key::CtrlW;
                    default: break;
                }
            }
            if (ch == 0) continue;
            if (ch >= 0xD800 && ch <= 0xDBFF) { pendingHigh = ch; continue; }
            if (ch >= 0xDC00 && ch <= 0xDFFF && pendingHigh) {
                cp = 0x10000 + ((pendingHigh - 0xD800) << 10) + (ch - 0xDC00);
                pendingHigh = 0;
                return Key::Char;
            }
            if (ch < 32) continue;
            cp = ch;
            return Key::Char;
        }
#else
        unsigned char c;
        if (::read(0, &c, 1) != 1) return Key::CtrlD;
        switch (c) {
            case '\r': case '\n': return Key::Enter;
            case 127: case 8: return Key::Backspace;
            case '\t': return Key::Tab;
            case 3: return Key::CtrlC;
            case 4: return Key::CtrlD;
            case 1: return Key::Home;
            case 5: return Key::End;
            case 21: return Key::CtrlU;
            case 11: return Key::CtrlK;
            case 12: return Key::CtrlL;
            case 23: return Key::CtrlW;
            case 27: {
                unsigned char s[3];
                if (::read(0, &s[0], 1) != 1 || ::read(0, &s[1], 1) != 1) return Key::None;
                if (s[0] == '[' || s[0] == 'O') {
                    switch (s[1]) {
                        case 'A': return Key::Up;
                        case 'B': return Key::Down;
                        case 'C': return Key::Right;
                        case 'D': return Key::Left;
                        case 'H': return Key::Home;
                        case 'F': return Key::End;
                        default: break;
                    }
                    if (s[1] >= '0' && s[1] <= '9') {
                        if (::read(0, &s[2], 1) != 1) return Key::None;
                        if (s[2] == '~') {
                            if (s[1] == '3') return Key::Delete;
                            if (s[1] == '1' || s[1] == '7') return Key::Home;
                            if (s[1] == '4' || s[1] == '8') return Key::End;
                        }
                    }
                }
                return Key::None;
            }
            default: break;
        }
        if (c < 32) return Key::None;
        // UTF-8
        int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        cp = extra == 3 ? (c & 7) : extra == 2 ? (c & 15) : extra == 1 ? (c & 31) : c;
        for (int i = 0; i < extra; i++) {
            unsigned char d;
            if (::read(0, &d, 1) != 1) break;
            cp = (cp << 6) | (d & 63);
        }
        return Key::Char;
#endif
    }

    void write(const std::string& s) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        std::fflush(stdout);
    }

    // kolorowanie składni wpisywanej linii (bez pełnego leksera — linia może być niedokończona)
    static std::string colorize(const std::string& t) {
        static const bool off = std::getenv("NO_COLOR") != nullptr;
        if (off) return t;
        std::string o;
        size_t i = 0, n = t.size();
        auto isId = [](unsigned char c) { return std::isalnum(c) || c == '_' || c >= 0x80; };
        while (i < n) {
            unsigned char c = (unsigned char)t[i];
            if (c == '#') { o += "\x1b[90m" + t.substr(i) + "\x1b[0m"; break; }
            size_t pre = 0;
            while (pre < 2 && i + pre < n && std::strchr("fFbBrR$", t[i + pre])) pre++;
            if (i + pre < n && (t[i + pre] == '"' || t[i + pre] == '\'') && (pre == 0 || i == 0 || !isId((unsigned char)t[i - 1]))) {
                char q = t[i + pre];
                size_t j = i + pre + 1;
                bool triple = j + 1 < n && t[j] == q && t[j + 1] == q;
                if (triple) j += 2;
                while (j < n) {
                    if (t[j] == '\\') { j += 2; continue; }
                    if (t[j] == q) {
                        if (!triple) { j++; break; }
                        if (j + 2 < n && t[j + 1] == q && t[j + 2] == q) { j += 3; break; }
                    }
                    j++;
                }
                if (j > n) j = n;
                o += "\x1b[32m" + t.substr(i, j - i) + "\x1b[0m";
                i = j;
                continue;
            }
            if (std::isdigit(c) && (i == 0 || !isId((unsigned char)t[i - 1]))) {
                size_t j = i;
                while (j < n && (std::isalnum((unsigned char)t[j]) || t[j] == '_' || (t[j] == '.' && j + 1 < n && std::isdigit((unsigned char)t[j + 1])))) j++;
                o += "\x1b[36m" + t.substr(i, j - i) + "\x1b[0m";
                i = j;
                continue;
            }
            if (isId(c)) {
                size_t j = i;
                while (j < n && isId((unsigned char)t[j])) j++;
                std::string w = t.substr(i, j - i);
                if (w == "true" || w == "false" || w == "none" || w == "this") o += "\x1b[33m" + w + "\x1b[0m";
                else if (isKeyword(w)) o += "\x1b[95m" + w + "\x1b[0m";
                else if (j < n && t[j] == '(') o += "\x1b[94m" + w + "\x1b[0m";
                else o += w;
                i = j;
                continue;
            }
            o += (char)c;
            i++;
        }
        return o;
    }

    void refresh(const std::string& prompt, const std::vector<uint32_t>& buf, size_t pos) {
        std::string s = "\r" + prompt + colorize(utf8Encode(buf)) + "\x1b[K";
        size_t back = buf.size() - pos;
        if (back) s += "\x1b[" + std::to_string(back) + "D";
        write(s);
    }

    // false = koniec wejścia (Ctrl+D / Ctrl+Z na pustej linii albo EOF)
    bool readLine(const std::string& prompt, std::string& out) {
        out.clear();
        if (!interactive) {
            write(prompt);
            int c;
            bool any = false;
            while ((c = std::fgetc(stdin)) != EOF) { any = true; if (c == '\n') break; out += (char)c; }
            if (!out.empty() && out.back() == '\r') out.pop_back();
            for (size_t b; (b = out.find("\xEF\xBB\xBF")) != std::string::npos;) out.erase(b, 3);   // BOM z potoku
            return any;
        }
        std::vector<uint32_t> buf;
        size_t pos = 0;
        size_t hidx = history.size();
        std::vector<uint32_t> saved;
        write(prompt);
        rawOn();
        bool result = true;
        for (;;) {
            uint32_t cp = 0;
            Key k = readKey(cp);
            if (k == Key::Enter) { write("\r\n"); break; }
            if (k == Key::CtrlD) {
                if (buf.empty()) { write("\r\n"); result = false; break; }
                if (pos < buf.size()) buf.erase(buf.begin() + pos);
            } else if (k == Key::CtrlC) {
                write("^C\r\n");
                buf.clear();
                pos = 0;
                out = "\x03";
                rawOff();
                return true;
            } else if (k == Key::Char) {
                buf.insert(buf.begin() + pos, cp);
                pos++;
            } else if (k == Key::Backspace) {
                if (pos > 0) { buf.erase(buf.begin() + pos - 1); pos--; }
            } else if (k == Key::Delete) {
                if (pos < buf.size()) buf.erase(buf.begin() + pos);
            } else if (k == Key::Left) {
                if (pos > 0) pos--;
            } else if (k == Key::Right) {
                if (pos < buf.size()) pos++;
            } else if (k == Key::Home) {
                pos = 0;
            } else if (k == Key::End) {
                pos = buf.size();
            } else if (k == Key::CtrlU) {
                buf.erase(buf.begin(), buf.begin() + pos);
                pos = 0;
            } else if (k == Key::CtrlK) {
                buf.erase(buf.begin() + pos, buf.end());
            } else if (k == Key::CtrlW) {
                size_t st = pos;
                while (st > 0 && buf[st - 1] == ' ') st--;
                while (st > 0 && buf[st - 1] != ' ') st--;
                buf.erase(buf.begin() + st, buf.begin() + pos);
                pos = st;
            } else if (k == Key::CtrlL) {
                write("\x1b[2J\x1b[H");
            } else if (k == Key::Up || k == Key::Down) {
                if (history.empty()) continue;
                if (hidx == history.size()) saved = buf;
                if (k == Key::Up && hidx > 0) hidx--;
                else if (k == Key::Down && hidx < history.size()) hidx++;
                else continue;
                if (hidx == history.size()) buf = saved;
                else {
                    std::string h = history[hidx];
                    std::replace(h.begin(), h.end(), '\n', ' ');
                    buf = utf8Decode(h);
                }
                pos = buf.size();
            } else if (k == Key::Tab && complete) {
                std::string line = utf8Encode(buf);
                std::string before = utf8Encode(buf, 0, pos);
                size_t start = 0;
                auto cands = complete(line, before.size(), start);
                if (cands.empty()) continue;
                std::string word = before.substr(start);
                // wspólny prefiks
                std::string common = cands[0];
                for (auto& c : cands) {
                    size_t i = 0;
                    while (i < common.size() && i < c.size() && common[i] == c[i]) i++;
                    common.resize(i);
                }
                if (common.size() > word.size()) {
                    auto add = utf8Decode(common.substr(word.size()));
                    buf.insert(buf.begin() + pos, add.begin(), add.end());
                    pos += add.size();
                } else if (cands.size() > 1) {
                    std::string list = "\r\n";
                    size_t shown = 0;
                    for (auto& c : cands) {
                        if (shown++ == 60) { list += "..."; break; }
                        list += c + "  ";
                    }
                    write(list + "\r\n");
                }
            }
            refresh(prompt, buf, pos);
        }
        rawOff();
        out = utf8Encode(buf);
        return result;
    }
};

const char* kKeywords[] = {
    "fun", "met", "con", "class", "struct", "interface", "enum", "return", "if", "elif", "else", "while", "for",
    "in", "to", "step", "break", "continue", "match", "case", "try", "except", "finally", "raise", "import", "from",
    "as", "with", "defer", "const", "true", "false", "none", "and", "or", "not", "is", "lambda", "this", "super",
    "async", "await", "spawn", "parallel", "yield", "global", "nonlocal", "type", "select", "where", "orderby",
    "group", "by", "join", "on", "equals", "into", "let", "test", "xor", "static", "private", "protected", "public",
    "get", "set", "prop", nullptr
};

} // namespace

static std::vector<std::string> completeNames(Interp& I, const EnvRef& env, const std::string& line, size_t cursor, size_t& start) {
    std::vector<std::string> out;
    size_t s = cursor;
    while (s > 0) {
        unsigned char c = (unsigned char)line[s - 1];
        if (std::isalnum(c) || c == '_' || c >= 0x80) s--;
        else break;
    }
    start = s;
    std::string word = line.substr(s, cursor - s);
    auto addIf = [&](const std::string& n) {
        if (n.compare(0, word.size(), word) == 0 && n.rfind("__", 0) != 0) out.push_back(n);
    };
    if (s > 0 && line[s - 1] == '.') {
        // atrybuty: obiekt = łańcuch nazw przed kropką (a.b.c)
        size_t e = s - 1, b = e;
        while (b > 0) {
            unsigned char c = (unsigned char)line[b - 1];
            if (std::isalnum(c) || c == '_' || c == '.' || c >= 0x80) b--;
            else break;
        }
        std::string chain = line.substr(b, e - b);
        if (chain.empty()) return out;
        try {
            std::vector<std::string> parts;
            size_t p0 = 0;
            for (;;) {
                size_t d = chain.find('.', p0);
                parts.push_back(chain.substr(p0, d == std::string::npos ? std::string::npos : d - p0));
                if (d == std::string::npos) break;
                p0 = d + 1;
            }
            Value v = I.lookup(intern(parts[0]), env, nullptr);
            for (size_t i = 1; i < parts.size(); i++) v = I.getAttr(v, intern(parts[i]));
            std::vector<std::string> names;
            if (isKind(v, Kind::Instance)) {
                auto* inst = as<InstanceObj>(v);
                for (auto& f : inst->fields) names.push_back(nameOf(f.first));
                for (ClassObj* c : inst->cls->mro) for (auto& a : c->attrs) names.push_back(nameOf(a.first));
            } else if (isKind(v, Kind::Class)) {
                for (ClassObj* c : as<ClassObj>(v)->mro) for (auto& a : c->attrs) names.push_back(nameOf(a.first));
            } else if (isKind(v, Kind::Module)) {
                auto* m = as<ModuleObj>(v);
                for (auto& n : m->natives) names.push_back(nameOf(n.first));
                if (m->env) for (auto& var : m->env->vars) names.push_back(nameOf(var.name));
            } else {
                static const char* common[] = {
                    "append", "extend", "insert", "pop", "remove", "sort", "index", "count", "clear", "copy",
                    "keys", "values", "items", "get", "update", "add", "discard", "split", "join", "strip", "lower",
                    "upper", "replace", "startswith", "endswith", "find", "format", "encode", "decode", "where",
                    "select", "order_by", "group_by", "to_list", "first", "sum", "min", "max", "average", "any",
                    "all", "take", "skip", "distinct", "real", "imag", "conj", nullptr};
                for (int i = 0; common[i]; i++) {
                    Value tmp;
                    if (I.tryGetAttr(v, intern(common[i]), tmp)) names.push_back(common[i]);
                }
            }
            for (auto& n : names) addIf(n);
        } catch (...) {
        }
    } else {
        for (Env* e = env.get(); e; e = e->parent.get())
            for (auto& v : e->vars) addIf(nameOf(v.name));
        for (int i = 0; kKeywords[i]; i++) addIf(kKeywords[i]);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

static int repl(Interp& I) {
    if (langEnglish())
        std::printf("%s\nType exit() to quit. Blocks in { } may span several lines; in the console ';' after the\n"
                    "last statement is optional. Arrows: history and editing, Tab: completion, %%time <expr>: timing.\n",
                    "Axiom 0.3.1 (stage 1: Axiom Core — interpreter)");
    else
        std::printf("%s\nWpisz exit() aby zakończyć. Bloki w { } mogą obejmować wiele linii;\n"
                    "w konsoli ';' po ostatniej instrukcji można pominąć. Strzałki: historia i edycja,\n"
                    "Tab: podpowiedzi, %%time <wyrażenie>: pomiar czasu.\n", kVersion);
    std::fflush(stdout);
    auto mod = makeObj<ModuleObj>("__main__");
    mod->env = I.makeModuleEnv("<repl>", mod.get());
    I.scriptDir = ".";
    I.replMode = true;
    LineEditor ed;
    ed.complete = [&](const std::string& line, size_t cursor, size_t& start) {
        return completeNames(I, mod->env, line, cursor, start);
    };
    std::string buffer;
    for (;;) {
        std::string line;
        if (!ed.readLine(buffer.empty() ? ">>> " : "... ", line)) { if (!ed.interactive) std::printf("\n"); break; }
        if (line == "\x03") { buffer.clear(); continue; }   // Ctrl+C: porzuć wpis
        buffer += line + "\n";
        if (openDepth(buffer) > 0) continue;
        // linia zakończona operatorem — czekamy na kontynuację
        std::string trimmed = buffer.substr(0, buffer.find_last_not_of(" \t\r\n") + 1);
        if (!trimmed.empty() && std::strchr("+-*/%=,.|&^<>", trimmed.back()) && line.find_first_not_of(" \t") != std::string::npos) continue;
        std::string src;
        src.swap(buffer);
        ed.addHistory(src);
        // polecenia magiczne
        bool timing = false;
        size_t fs = src.find_first_not_of(" \t");
        if (fs != std::string::npos && src.compare(fs, 5, "%time") == 0) {
            timing = true;
            src = src.substr(fs + 5);
        }
        auto t0 = std::chrono::steady_clock::now();
        try {
            I.runModuleSource(src, "<repl>", mod->env);
        } catch (AxThrow& e) {
            std::fflush(stdout);
            std::fprintf(stderr, "%s\n", I.formatException(e.exc).c_str());
        } catch (SyntaxError& se) {
            std::fprintf(stderr, "%s\n", se.report().c_str());
        } catch (ExitRequest& ex) {
            return ex.code;
        }
        if (timing) {
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::printf("%s: %.3f ms\n", L("czas", "time"), ms);
        }
        I.frames.clear();
        I.handling.clear();
        std::fflush(stdout);
    }
    return 0;
}

static std::string g_selfExe;

static int realMain(std::vector<std::string> args, const std::string& exeDir) {
    static char outbuf[1 << 16];
    std::setvbuf(stdout, outbuf, _IOFBF, sizeof outbuf);
    if (!g_selfExe.empty() && loadEmbedded(g_selfExe)) {   // program zbudowany przez axiom build
        Interp I;
        g_findModule = [&I](const std::string& dotted, int level, const std::string& from, std::string& path, std::string& src) {
            return I.findModule(dotted, level, &from, path, src);
        };
        for (int k = 0; k < 10; k++) I.searchPaths.push_back("app/lib" + std::to_string(k));
        addSearchPaths(I, exeDir);
        I.argv.push_back(g_selfExe);
        for (auto& a : args) I.argv.push_back(a);
        try { return I.runFile("app/main.ax"); } catch (ExitRequest& ex) { std::fflush(stdout); return ex.code; }
    }
    // --lang=en / --lang en (przed poleceniem): język komunikatów, nadpisuje AXIOM_LANG
    while (!args.empty() && args[0].rfind("--lang", 0) == 0) {
        std::string v = args[0].size() > 7 && args[0][6] == '=' ? args[0].substr(7) : "";
        args.erase(args.begin());
        if (v.empty() && !args.empty()) { v = args[0]; args.erase(args.begin()); }
        setLanguage(v);
    }
    Interp I;
    I.selfExe = g_selfExe;
    g_findModule = [&I](const std::string& dotted, int level, const std::string& from, std::string& path, std::string& src) {
        return I.findModule(dotted, level, &from, path, src);
    };
    addSearchPaths(I, exeDir);
    if (args.empty()) return repl(I);
    std::string cmd = args[0];
    if (cmd == "--version" || cmd == "-v" || cmd == "version") { std::printf("%s\n", langEnglish() ? "Axiom 0.3.1 (stage 1: Axiom Core — interpreter)" : kVersion); return 0; }
    if (cmd == "--help" || cmd == "-h" || cmd == "help") { usage(); return 0; }
    std::vector<std::string> rest(args.begin() + 1, args.end());
    if (cmd == "new" || cmd == "init" || cmd == "add" || cmd == "remove" || cmd == "install" || cmd == "update" || cmd == "deps")
        return toolPkg(I, cmd, rest);
    if (cmd == "prof") {   // axiom prof [--top N] [--sort total|self|calls] plik.ax [arg...]
        size_t top = 25;
        std::string sortBy = "total";
        size_t i = 0;
        for (; i < rest.size() && rest[i].rfind("--", 0) == 0; i++) {
            if (rest[i] == "--top" && i + 1 < rest.size()) top = (size_t)std::max(1, std::atoi(rest[++i].c_str()));
            else if (rest[i] == "--sort" && i + 1 < rest.size()) sortBy = rest[++i];
            else { std::fprintf(stderr, "axiom prof: %s %s\n", L("nieznana opcja", "unknown option"), rest[i].c_str()); return 2; }
        }
        if (i >= rest.size()) { std::fprintf(stderr, "%s\n", L("użycie: axiom prof [--top N] [--sort total|self|calls] plik.ax [arg...]", "usage: axiom prof [--top N] [--sort total|self|calls] file.ax [arg...]")); return 2; }
        setupProject(I, rest[i]);
        for (size_t k = i; k < rest.size(); k++) I.argv.push_back(rest[k]);
        I.profiling = true;
        auto t0 = std::chrono::steady_clock::now();
        int rc;
        try { rc = I.runFile(rest[i]); } catch (ExitRequest& ex) { rc = ex.code; }
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        I.profiling = false;
        I.profReport(top, sortBy);
        std::fprintf(stderr, "%s: %.1f ms\n", L("Czas całego programu", "Total program time"), ms);
        return rc;
    }
    if (cmd == "fmt") return toolFmt(rest);
    if (cmd == "lint") return toolLint(rest);
    if (cmd == "doc") return toolDoc(rest);
    if (cmd == "migrate") return toolMigrate(rest);
    if (cmd == "lsp") return runLanguageServer();
    if (cmd == "build") return toolBuild(I, rest, g_selfExe);
    if (cmd == "dap") return runDebugAdapter(I);
    if (cmd == "test") {
        std::string filter, junit, lcov;
        bool cover = false;
        std::vector<std::string> paths;
        for (size_t i = 0; i < rest.size(); i++) {
            if (rest[i] == "--filter" && i + 1 < rest.size()) filter = rest[++i];
            else if (rest[i] == "--junit" && i + 1 < rest.size()) junit = rest[++i];
            else if (rest[i] == "--trials" && i + 1 < rest.size()) I.propTrials = std::max(1, std::atoi(rest[++i].c_str()));
            else if (rest[i] == "--seed" && i + 1 < rest.size()) {
                if (rest[++i] == "random") {
                    I.propSeed = (uint64_t)std::chrono::system_clock::now().time_since_epoch().count() % 1000000007ull;
                    std::printf("seed: %llu\n", (unsigned long long)I.propSeed);
                } else I.propSeed = std::strtoull(rest[i].c_str(), nullptr, 10);
            }
            else if (rest[i] == "--coverage") cover = true;
            else if (rest[i] == "--lcov" && i + 1 < rest.size()) { cover = true; lcov = rest[++i]; }
            else paths.push_back(rest[i]);
        }
        I.coverage = cover;
        if (paths.empty()) {
            std::string root = setupProject(I, ".");
            std::error_code tec;
            if (!root.empty() && std::filesystem::is_directory(std::filesystem::u8path(root + "/tests"), tec)) paths.push_back(root + "/tests");
            else paths.push_back(".");
        } else setupProject(I, paths[0]);
        std::vector<std::string> files = collectAxFiles(paths, true);
        if (files.empty()) {
            std::fprintf(stderr, "%s\n", L("axiom test: nie znaleziono plików .ax z testami", "axiom test: no .ax files with tests found"));
            return 2;
        }
        int rc;
        try {
            rc = I.runTests(files, filter, junit);
        } catch (ExitRequest& ex) {
            std::fflush(stdout);
            rc = ex.code;
        }
        if (cover) {
            I.coverage = false;
            // biblioteka standardowa (lib/ obok interpretera) nie jest mierzona, chyba że testujemy właśnie ją
            std::vector<std::string> ex;
            for (auto& d : {exeDir + "/../lib", exeDir + "/lib"}) {
                bool tested = false;
                for (auto& p : paths) {
                    std::error_code e1;
                    auto a = std::filesystem::weakly_canonical(std::filesystem::u8path(p), e1), b = std::filesystem::weakly_canonical(std::filesystem::u8path(d), e1);
                    auto as = a.generic_u8string(), bs = b.generic_u8string();
                    if (std::string(as.begin(), as.end()).rfind(std::string(bs.begin(), bs.end()), 0) == 0) tested = true;
                }
                if (!tested) ex.push_back(d);
            }
            coverageReport(I, lcov, ex);
        }
        return rc;
    }
    if (cmd == "check" || cmd == "needs") {
        if (rest.empty()) { usage(); return 2; }
        for (auto& a : rest) if (a != "--fix") { setupProject(I, a); break; }
        return cmd == "check" ? toolCheck(rest) : toolNeeds(rest);
    }
    if (cmd == "tokens") {
        if (args.size() < 2) { usage(); return 2; }
        std::string src;
        if (!readAllFile(args[1], src)) { std::fprintf(stderr, "axiom: %s%s'\n", tr("nie można otworzyć pliku '").c_str(), args[1].c_str()); return 2; }
        try {
            {
                Lexer lx(src, args[1]);
                for (auto& t : lx.run()) {
                    const char* tn[] = {"END", "NL", "IDENT", "KEYWORD", "INT", "FLOAT", "STRING", "FSTRING", "OP"};
                    std::printf("%4d:%-3d %-8s %s\n", t.line, t.col, tn[(int)t.type],
                                t.type == Tok::Int ? std::to_string(t.ival).c_str() : t.text.c_str());
                }
            }
        } catch (SyntaxError& se) {
            std::fprintf(stderr, "%s\n", se.report().c_str());
            return 1;
        }
        return 0;
    }
    size_t fileIdx = 0;
    if (cmd == "run") {
        if (args.size() < 2 || args[1].rfind("-", 0) == 0) {   // axiom run w katalogu projektu: [package].main
            std::string root = setupProject(I, ".");
            if (root.empty()) { usage(); return 2; }
            args.insert(args.begin() + 1, projectMain(I, root));
        }
        fileIdx = 1;
    }
    setupProject(I, args[fileIdx]);
    for (size_t i = fileIdx; i < args.size(); i++) I.argv.push_back(args[i]);
    try {
        return I.runFile(args[fileIdx]);
    } catch (ExitRequest& ex) {
        std::fflush(stdout);
        return ex.code;
    }
}

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    std::vector<std::string> args;
    for (int i = 1; i < argc; i++) args.push_back(narrow(wargv[i]));
    std::string exe = narrow(wargv[0]);
    wchar_t full[MAX_PATH];
    if (GetModuleFileNameW(nullptr, full, MAX_PATH)) exe = narrow(full);
    g_selfExe = exe;
    size_t s = exe.find_last_of("/\\");
    int rc = realMain(args, s == std::string::npos ? "" : exe.substr(0, s));
    std::fflush(stdout);
    return rc;
}
#else
int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    std::string exe = argv[0];
#ifdef __APPLE__
    char full[4096];
    uint32_t len = sizeof full;
    if (_NSGetExecutablePath(full, &len) == 0) exe = full;
#else
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) exe = self.string();
#endif
    g_selfExe = exe;
    size_t s = exe.find_last_of('/');
    int rc = realMain(args, s == std::string::npos ? "" : exe.substr(0, s));
    std::fflush(stdout);
    return rc;
}
#endif
