// Axiom — axiom build: samodzielny plik wykonywalny (interpreter + skrypt + użyte moduły .ax).
// Do kopii axiom(.exe) dopisywany jest pakiet plików i stopka "AXIOMPKG" + przesunięcie pakietu.
// Przy starcie program sprawdza, czy ma dołączony pakiet; jeśli tak — uruchamia app/main.ax z pamięci.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "interp.h"
#include "tools.h"
#include <filesystem>
#include <regex>
#include <set>
#include <map>
#include <cstring>
#include "parser.h"

namespace ax {

std::unordered_map<std::string, std::string> g_embedded;   // ścieżka wirtualna -> zawartość

namespace fs = std::filesystem;

static std::string normSlashes(std::string p) {
    for (auto& c : p) if (c == '\\') c = '/';
    while (p.size() > 2 && p.compare(0, 2, "./") == 0) p = p.substr(2);
    return p;
}

bool embeddedFile(const std::string& path, std::string& out) {
    if (g_embedded.empty()) return false;
    auto u = fs::u8path(normSlashes(path)).lexically_normal().generic_u8string();
    std::string p = normSlashes(std::string(u.begin(), u.end()));
    auto it = g_embedded.find(p);
    if (it == g_embedded.end()) return false;
    out = it->second;
    return true;
}

bool embeddedNative(const std::string& baseName, std::string& out) {
    for (auto& kv : g_embedded) {
        const std::string& k = kv.first;
        if (k.size() >= baseName.size() && k.compare(k.size() - baseName.size(), baseName.size(), baseName) == 0 &&
            (k.size() == baseName.size() || k[k.size() - baseName.size() - 1] == '/')) { out = kv.second; return true; }
    }
    return false;
}

static const char kMagic[8] = {'A', 'X', 'I', 'O', 'M', 'P', 'K', 'G'};

static void put64(std::string& s, uint64_t v) { for (int i = 0; i < 8; i++) s += (char)((v >> (8 * i)) & 255); }
static uint64_t get64(const std::string& s, size_t at) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | (unsigned char)s[at + (size_t)i]; return v; }

bool loadEmbedded(const std::string& exePath) {
    std::FILE* f = openFileUtf8(exePath, "rb");
    if (!f) return false;
    if (std::fseek(f, -16, SEEK_END) != 0) { std::fclose(f); return false; }
    char tail[16];
    if (std::fread(tail, 1, 16, f) != 16 || std::memcmp(tail + 8, kMagic, 8) != 0) { std::fclose(f); return false; }
    uint64_t off = 0;
    for (int i = 7; i >= 0; i--) off = (off << 8) | (unsigned char)tail[i];
    std::fseek(f, 0, SEEK_END);
    long end = std::ftell(f) - 16;
    std::string data((size_t)(end - (long)off), '\0');
    std::fseek(f, (long)off, SEEK_SET);
    size_t got = std::fread(&data[0], 1, data.size(), f);
    std::fclose(f);
    if (got != data.size()) return false;
    size_t i = 0;
    while (i + 16 <= data.size()) {
        uint64_t nl = get64(data, i); i += 8;
        std::string name = data.substr(i, (size_t)nl); i += (size_t)nl;
        uint64_t cl = get64(data, i); i += 8;
        g_embedded[name] = data.substr(i, (size_t)cl); i += (size_t)cl;
    }
    return !g_embedded.empty();
}

// ---------------------------------------------------------------- zbieranie modułów
namespace {
struct Collector {
    std::vector<std::string> searchDirs;
    std::map<std::string, std::string> files;   // nazwa wirtualna -> zawartość
    std::set<std::string> seen;
    std::vector<std::string> notes;

    bool tryAdd(const fs::path& real, const std::string& virt) {
        std::string src;
        auto u = real.u8string();
        if (!readAllFile(std::string(u.begin(), u.end()), src)) return false;
        if (seen.count(virt)) return true;
        seen.insert(virt);
        files[virt] = src;
        scan(src, real.parent_path(), virt.substr(0, virt.find_last_of('/')));
        return true;
    }
    void resolve(const std::string& dotted, int level, const fs::path& fileDir, const std::string& virtDir) {
        std::string rel = dotted;
        for (auto& c : rel) if (c == '.') c = '/';
        static const std::set<std::string> native = {"math", "time", "random", "sys", "os", "os.path", "json", "re", "datetime", "shutil",
                                                     "glob", "base64", "hashlib", "uuid", "statistics", "csv", "subprocess", "itertools",
                                                     "functools", "wykres", "pyplot", "ffi", "zadania", "gpu", "python"};
        if (level == 0 && native.count(dotted)) return;
        std::vector<std::pair<fs::path, std::string>> cands;
        if (level > 0) {
            fs::path d = fileDir;
            std::string vd = virtDir;
            for (int i = 1; i < level; i++) { d = d.parent_path(); vd = vd.substr(0, vd.find_last_of('/')); }
            cands.push_back({d, vd});
        } else {
            cands.push_back({fileDir, virtDir});
            for (size_t k = 0; k < searchDirs.size(); k++) cands.push_back({fs::u8path(searchDirs[k]), "app/lib" + std::to_string(k)});
        }
        for (auto& c : cands) {
            if (tryAdd(c.first / fs::u8path(rel + ".ax"), c.second + "/" + rel + ".ax")) return;
            if (tryAdd(c.first / fs::u8path(rel) / "module.ax", c.second + "/" + rel + "/module.ax")) return;
        }
        notes.push_back("nie znaleziono modułu '" + dotted + "' (zostanie pominięty)");
    }
    void scan(const std::string& src, const fs::path& dir, const std::string& virtDir) {
        std::regex imp(R"((?:^|[;{}\n])\s*import\s+([A-Za-z_][\w.]*))");
        std::regex from(R"((?:^|[;{}\n])\s*from\s+(\.*)([A-Za-z_][\w.]*)?\s+import\s)");
        for (auto it = std::sregex_iterator(src.begin(), src.end(), imp); it != std::sregex_iterator(); ++it) {
            std::string m = (*it)[1].str();
            if (m == "c" || m == "py") continue;
            resolve(m, 0, dir, virtDir);
        }
        for (auto it = std::sregex_iterator(src.begin(), src.end(), from); it != std::sregex_iterator(); ++it)
            resolve((*it)[2].str(), (int)(*it)[1].length(), dir, virtDir);
    }
};
}   // namespace

int toolBuild(Interp& I, const std::vector<std::string>& args, const std::string& selfExe) {
    std::string in, out;
    bool lib = false;
    for (size_t i = 0; i < args.size(); i++) {
        if ((args[i] == "-o" || args[i] == "--out") && i + 1 < args.size()) out = args[++i];
        else if (args[i] == "--lib") lib = true;
        else in = args[i];
    }
    if (in.empty()) {
        std::fprintf(stderr, "%s\n", L("użycie: axiom build plik.ax [-o program.exe]   |   axiom build --lib modul.ax [-o modul.axc]", "usage: axiom build file.ax [-o program.exe]   |   axiom build --lib module.ax [-o module.axc]"));
        return 2;
    }
    std::string src;
    if (!readAllFile(in, src)) { std::fprintf(stderr, "axiom build: %s%s'\n", tr("nie można otworzyć pliku '").c_str(), in.c_str()); return 2; }
    Node* prog = nullptr;
    try {
        prog = parseSource(src, in);
    } catch (SyntaxError& se) {
        std::fprintf(stderr, "%s:%d:%d: %s: %s\n", se.file.c_str(), se.line, se.col, tr("błąd składni").c_str(), tr(se.what()).c_str());
        return 1;
    }
    if (lib) {   // biblioteka skompilowana: binarne drzewo składni, importowane jak moduł .ax (bez źródła)
        if (out.empty()) {
            out = in;
            size_t dot = out.rfind('.');
            if (dot != std::string::npos && out.find_first_of("/\\", dot) == std::string::npos) out.resize(dot);
            out += ".axc";
        }
        std::string blob = serializeAst(prog);
        if (!writeAllFile(out, blob)) { std::fprintf(stderr, "axiom build: nie można zapisać %s\n", out.c_str()); return 2; }
        std::printf("%s -> %s (%zu B)\n", in.c_str(), out.c_str(), blob.size());
        std::fflush(stdout);
        return 0;
    }
    if (out.empty()) {
        out = in;
        size_t dot = out.rfind('.');
        if (dot != std::string::npos && out.find_first_of("/\\", dot) == std::string::npos) out.resize(dot);
#ifdef _WIN32
        out += ".exe";
#endif
    }
    Collector col;
    col.searchDirs = I.searchPaths;
    fs::path inPath = fs::u8path(in);
    col.files["app/main.ax"] = src;
    col.seen.insert("app/main.ax");
    col.scan(src, inPath.parent_path().empty() ? fs::path(".") : inPath.parent_path(), "app");
    // pakiet
    std::string pkg;
    for (auto& f : col.files) {
        put64(pkg, f.first.size());
        pkg += f.first;
        put64(pkg, f.second.size());
        pkg += f.second;
    }
    std::string exe;
    if (!readAllFile(selfExe, exe)) { std::fprintf(stderr, "axiom build: nie można odczytać %s\n", selfExe.c_str()); return 2; }
    // jeśli sam interpreter ma już pakiet (budowanie z programu zbudowanego) — obcinamy go
    if (exe.size() > 16 && std::memcmp(exe.data() + exe.size() - 8, kMagic, 8) == 0) exe.resize((size_t)get64(exe, exe.size() - 16));
    uint64_t off = exe.size();
    exe += pkg;
    put64(exe, off);
    exe.append(kMagic, 8);
    if (!writeAllFile(out, exe)) { std::fprintf(stderr, "axiom build: nie można zapisać %s\n", out.c_str()); return 2; }
#ifndef _WIN32
    fs::permissions(fs::u8path(out), fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add);
#endif
    for (auto& n : col.notes) std::fprintf(stderr, "axiom build: %s\n", n.c_str());
    std::printf("%s -> %s (%zu %s, %.1f MB)\n", in.c_str(), out.c_str(), col.files.size(), L("plików .ax", ".ax files"), exe.size() / 1048576.0);
    std::fflush(stdout);
    return 0;
}

} // namespace ax
