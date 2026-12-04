// Axiom — pokrycie kodu testami (axiom test --coverage [--lcov plik.info]).
// Linie wykonywalne to linie instrukcji w blokach (zbierane z drzewa składni przy wczytaniu modułu);
// linia jest pokryta, gdy interpreter wykonał choć jedną instrukcję zaczynającą się w niej.
#include "interp.h"
#include "ast.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>

namespace ax {

namespace fs = std::filesystem;

namespace {

void collect(Node* n, std::set<int>& lines, int depth = 0) {
    if (!n || depth > 4000) return;
    if (n->k == NK::Block) {
        for (Node* s : n->list) {
            if (s && s->k != NK::Block && s->line > 0) lines.insert(s->line);
            collect(s, lines, depth + 1);
        }
    } else {
        for (Node* x : n->list) collect(x, lines, depth + 1);
    }
    collect(n->a, lines, depth + 1);
    collect(n->b, lines, depth + 1);
    collect(n->c, lines, depth + 1);
    collect(n->d, lines, depth + 1);
    for (Node* x : n->list2) collect(x, lines, depth + 1);
    if (n->fn) {
        collect(n->fn->body, lines, depth + 1);
        for (auto& p : n->fn->params) collect(p.deflt, lines, depth + 1);
    }
    if (n->cls) collect(n->cls->body, lines, depth + 1);
}

std::string normPath(const std::string& p) {
    std::error_code ec;
    fs::path c = fs::weakly_canonical(fs::u8path(p), ec);
    if (ec) return p;
    auto s = c.generic_u8string();
    return std::string(s.begin(), s.end());
}

std::string ranges(const std::vector<int>& v) {
    std::string out;
    for (size_t i = 0; i < v.size();) {
        size_t j = i;
        while (j + 1 < v.size() && v[j + 1] == v[j] + 1) j++;
        if (!out.empty()) out += ", ";
        out += std::to_string(v[i]);
        if (j > i) out += "-" + std::to_string(v[j]);
        i = j + 1;
    }
    return out;
}

} // namespace

void coverageCollect(Interp& I, Node* prog, const std::string& file) {
    std::set<int> lines;
    collect(prog, lines);
    I.covLines[file].insert(lines.begin(), lines.end());
}

void coverageHit(Interp& I, const std::string* file, int line) {
    static const std::string* lastFile = nullptr;
    static std::map<int, int64_t>* lastMap = nullptr;
    if (!file) return;
    if (file != lastFile) { lastFile = file; lastMap = &I.covHits[*file]; }
    (*lastMap)[line]++;
}

int coverageReport(Interp& I, const std::string& lcovPath, const std::vector<std::string>& excludeDirs) {
    struct FileCov { std::set<int> lines; std::map<int, int64_t> hits; };
    std::map<std::string, FileCov> files;
    for (auto& [f, ls] : I.covLines) {
        if (f.empty() || f[0] == '<') continue;
        std::string n = normPath(f);
        files[n].lines.insert(ls.begin(), ls.end());
    }
    for (auto& [f, hs] : I.covHits) {
        auto it = files.find(normPath(f));
        if (it == files.end()) continue;
        for (auto& [l, c] : hs) it->second.hits[l] += c;
    }
    std::vector<std::string> ex;
    for (auto& d : excludeDirs) { std::string n = normPath(d); if (!n.empty() && n.back() != '/') n += '/'; ex.push_back(n); }
    std::fflush(stdout);
    std::printf("\n%s\n", L("Pokrycie kodu (linie z instrukcjami):", "Code coverage (lines with statements):"));
    std::printf("  %-40s %7s %9s %7s   %s\n", L("plik", "file"), L("linie", "lines"), L("wykonane", "covered"), "%", L("niewykonane linie", "missed lines"));
    size_t total = 0, covered = 0;
    std::string lcov;
    std::error_code ec;
    auto cw = fs::current_path(ec).generic_u8string();
    std::string cwd = normPath(std::string(cw.begin(), cw.end()));
    if (!cwd.empty() && cwd.back() != '/') cwd += '/';
    for (auto& [f, fc] : files) {
        bool skip = false;
        for (auto& e : ex) if (f.rfind(e, 0) == 0) skip = true;
        std::string base = f.substr(f.find_last_of('/') + 1);
        if (base.rfind("test_", 0) == 0) skip = true;   // pliki z testami nie są mierzone
        if (skip || fc.lines.empty()) continue;
        std::vector<int> missed;
        size_t hit = 0;
        for (int l : fc.lines) { if (fc.hits.count(l)) hit++; else missed.push_back(l); }
        total += fc.lines.size();
        covered += hit;
        std::string shown = f.rfind(cwd, 0) == 0 ? f.substr(cwd.size()) : f;
        std::string miss = ranges(missed);
        if (miss.size() > 60) miss = miss.substr(0, 57) + "...";
        std::printf("  %-40s %7zu %9zu %6.1f%%   %s\n", shown.c_str(), fc.lines.size(), hit, 100.0 * (double)hit / (double)fc.lines.size(), miss.c_str());
        lcov += "TN:\nSF:" + f + "\n";
        for (int l : fc.lines) { auto h = fc.hits.find(l); lcov += "DA:" + std::to_string(l) + "," + std::to_string(h == fc.hits.end() ? 0 : h->second) + "\n"; }
        lcov += "LF:" + std::to_string(fc.lines.size()) + "\nLH:" + std::to_string(hit) + "\nend_of_record\n";
    }
    if (total) std::printf("  %-40s %7zu %9zu %6.1f%%\n", L("RAZEM", "TOTAL"), total, covered, 100.0 * (double)covered / (double)total);
    else std::printf("  %s\n", L("(brak mierzonych plików — moduły z testami test_*.ax i biblioteka standardowa są pomijane)",
                                 "(no measured files — test_*.ax modules and the standard library are skipped)"));
    if (!lcovPath.empty()) {
        std::FILE* fp = openFileUtf8(lcovPath, "wb");
        if (!fp) { std::fprintf(stderr, "axiom test: %s %s\n", L("nie można zapisać", "cannot write"), lcovPath.c_str()); return 1; }
        std::fwrite(lcov.data(), 1, lcov.size(), fp);
        std::fclose(fp);
        std::printf("%s: %s\n", L("Zapisano raport LCOV", "LCOV report written"), lcovPath.c_str());
    }
    std::fflush(stdout);
    return 0;
}

} // namespace ax
