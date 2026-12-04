// Axiom — kompresja: DEFLATE (własna implementacja), moduły zlib, gzip, zipfile.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "native.h"
#include "tools.h"
#include <algorithm>
#include <cstring>
#include <ctime>
#include <filesystem>

namespace ax {

using namespace nat;
namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------- sumy kontrolne
uint32_t crc32Of(const std::string& d, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (unsigned char ch : d) crc = table[(crc ^ ch) & 255] ^ (crc >> 8);
    return ~crc;
}
uint32_t adler32Of(const std::string& d, uint32_t adler = 1) {
    uint32_t a = adler & 0xffff, b = adler >> 16;
    for (unsigned char ch : d) { a = (a + ch) % 65521; b = (b + a) % 65521; }
    return (b << 16) | a;
}

// ---------------------------------------------------------------- INFLATE
const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint16_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint16_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

struct Huff { uint16_t count[16]; uint16_t symbol[288]; };
struct Inflater {
    const unsigned char* in;
    size_t n, pos = 0;
    uint32_t bitBuf = 0;
    int bitCnt = 0;
    std::string out;
    bool fail = false;

    int bits(int need) {
        uint32_t v = bitBuf;
        while (bitCnt < need) {
            if (pos >= n) { fail = true; return 0; }
            v |= (uint32_t)in[pos++] << bitCnt;
            bitCnt += 8;
        }
        bitBuf = v >> need;
        bitCnt -= need;
        return (int)(v & ((1u << need) - 1));
    }
    static bool construct(Huff& h, const uint16_t* length, int count) {
        std::memset(h.count, 0, sizeof h.count);
        for (int i = 0; i < count; i++) h.count[length[i]]++;
        if (h.count[0] == count) return true;
        int left = 1;
        for (int len = 1; len < 16; len++) { left <<= 1; left -= h.count[len]; if (left < 0) return false; }
        uint16_t offs[16];
        offs[1] = 0;
        for (int len = 1; len < 15; len++) offs[len + 1] = (uint16_t)(offs[len] + h.count[len]);
        for (int i = 0; i < count; i++) if (length[i]) h.symbol[offs[length[i]]++] = (uint16_t)i;
        return true;
    }
    int decode(const Huff& h) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; len++) {
            code |= bits(1);
            if (fail) return -1;
            int count = h.count[len];
            if (code - count < first) return h.symbol[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        fail = true;
        return -1;
    }
    bool codes(const Huff& lit, const Huff& dist) {
        for (;;) {
            int sym = decode(lit);
            if (fail) return false;
            if (sym < 256) { out += (char)sym; continue; }
            if (sym == 256) return true;
            sym -= 257;
            if (sym >= 29) return false;
            int len = kLenBase[sym] + bits(kLenExtra[sym]);
            int ds = decode(dist);
            if (fail || ds >= 30) return false;
            size_t d = (size_t)kDistBase[ds] + (size_t)bits(kDistExtra[ds]);
            if (fail || d > out.size()) return false;
            size_t from = out.size() - d;
            for (int k = 0; k < len; k++) out += out[from + (size_t)k];
        }
    }
    bool run() {
        static Huff fixedLit, fixedDist;
        static bool fixedInit = false;
        if (!fixedInit) {
            uint16_t l[288];
            int i = 0;
            for (; i < 144; i++) l[i] = 8;
            for (; i < 256; i++) l[i] = 9;
            for (; i < 280; i++) l[i] = 7;
            for (; i < 288; i++) l[i] = 8;
            construct(fixedLit, l, 288);
            for (i = 0; i < 30; i++) l[i] = 5;
            construct(fixedDist, l, 30);
            fixedInit = true;
        }
        int last;
        do {
            last = bits(1);
            int type = bits(2);
            if (fail) return false;
            if (type == 0) {
                bitBuf = 0; bitCnt = 0;
                if (pos + 4 > n) return false;
                unsigned len = in[pos] | (in[pos + 1] << 8), nlen = in[pos + 2] | (in[pos + 3] << 8);
                pos += 4;
                if ((len ^ 0xffff) != nlen || pos + len > n) return false;
                out.append((const char*)in + pos, len);
                pos += len;
            } else if (type == 1) {
                if (!codes(fixedLit, fixedDist)) return false;
            } else if (type == 2) {
                static const uint16_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
                int nlen = bits(5) + 257, ndist = bits(5) + 1, ncode = bits(4) + 4;
                if (fail || nlen > 286 || ndist > 30) return false;
                uint16_t lengths[320];
                std::memset(lengths, 0, sizeof lengths);
                for (int i = 0; i < ncode; i++) lengths[order[i]] = (uint16_t)bits(3);
                Huff lencode;
                if (!construct(lencode, lengths, 19)) return false;
                int idx = 0;
                while (idx < nlen + ndist) {
                    int sym = decode(lencode);
                    if (fail) return false;
                    if (sym < 16) lengths[idx++] = (uint16_t)sym;
                    else {
                        int len = 0, rep;
                        if (sym == 16) { if (idx == 0) return false; len = lengths[idx - 1]; rep = 3 + bits(2); }
                        else if (sym == 17) rep = 3 + bits(3);
                        else rep = 11 + bits(7);
                        if (fail || idx + rep > nlen + ndist) return false;
                        while (rep--) lengths[idx++] = (uint16_t)len;
                    }
                }
                if (lengths[256] == 0) return false;
                Huff lit, dist;
                if (!construct(lit, lengths, nlen) || !construct(dist, lengths + nlen, ndist)) return false;
                if (!codes(lit, dist)) return false;
            } else return false;
        } while (!last);
        return true;
    }
};
bool inflateRaw(const std::string& data, size_t offset, std::string& out, size_t* consumed = nullptr) {
    Inflater inf;
    inf.in = (const unsigned char*)data.data() + offset;
    inf.n = data.size() - offset;
    if (!inf.run()) return false;
    out = std::move(inf.out);
    if (consumed) *consumed = inf.pos;
    return true;
}

// ---------------------------------------------------------------- DEFLATE (LZ77 + stałe kody Huffmana)
struct BitWriter {
    std::string out;
    uint32_t buf = 0;
    int cnt = 0;
    void put(uint32_t v, int n) {
        buf |= v << cnt;
        cnt += n;
        while (cnt >= 8) { out += (char)(buf & 255); buf >>= 8; cnt -= 8; }
    }
    void putRev(uint32_t code, int n) {   // kody Huffmana idą od najstarszego bitu
        uint32_t r = 0;
        for (int i = 0; i < n; i++) r |= ((code >> i) & 1) << (n - 1 - i);
        put(r, n);
    }
    void flush() { if (cnt) { out += (char)(buf & 255); buf = 0; cnt = 0; } }
};
void putLit(BitWriter& w, int v) {
    if (v < 144) w.putRev((uint32_t)(0x30 + v), 8);
    else if (v < 256) w.putRev((uint32_t)(0x190 + v - 144), 9);
    else if (v < 280) w.putRev((uint32_t)(v - 256), 7);
    else w.putRev((uint32_t)(0xC0 + v - 280), 8);
}
std::string deflateRaw(const std::string& d, int level) {
    BitWriter w;
    size_t n = d.size();
    if (level <= 0 || n == 0) {   // bloki bez kompresji
        size_t pos = 0;
        do {
            size_t len = std::min<size_t>(65535, n - pos);
            w.put(pos + len >= n ? 1 : 0, 1);
            w.put(0, 2);
            w.flush();
            w.out += (char)(len & 255); w.out += (char)(len >> 8);
            w.out += (char)(~len & 255); w.out += (char)((~len >> 8) & 255);
            w.out.append(d, pos, len);
            pos += len;
        } while (pos < n);
        return w.out;
    }
    const int kHashBits = 15, kWindow = 32768;
    const size_t maxChain = level >= 9 ? 512 : level >= 6 ? 64 : 12;
    std::vector<int32_t> head((size_t)1 << kHashBits, -1), prev(n, -1);
    auto hash = [&](size_t i) { return (((uint32_t)(unsigned char)d[i] << 10) ^ ((uint32_t)(unsigned char)d[i + 1] << 5) ^ (unsigned char)d[i + 2]) & ((1u << kHashBits) - 1); };
    w.put(1, 1);
    w.put(1, 2);
    size_t i = 0;
    auto insert = [&](size_t p) { if (p + 2 < n) { uint32_t h = hash(p); prev[p] = head[h]; head[h] = (int32_t)p; } };
    auto longest = [&](size_t p, size_t& bestDist) -> size_t {
        size_t best = 0;
        if (p + 2 >= n) return 0;
        int32_t cand = head[hash(p)];
        size_t limit = std::min<size_t>(258, n - p), chain = 0;
        while (cand >= 0 && p - (size_t)cand <= (size_t)kWindow && chain++ < maxChain) {
            size_t c = (size_t)cand, len = 0;
            if (best == 0 || d[c + best] == d[p + best]) {
                while (len < limit && d[c + len] == d[p + len]) len++;
                if (len > best) { best = len; bestDist = p - c; if (len == limit) break; }
            }
            cand = prev[c];
        }
        return best >= 3 ? best : 0;
    };
    while (i < n) {
        size_t dist = 0, len = longest(i, dist);
        if (len >= 3 && level >= 4 && i + 1 < n) {   // leniwe dopasowanie: sprawdź, czy od następnego bajtu nie ma dłuższego
            insert(i);
            size_t d2 = 0, l2 = longest(i + 1, d2);
            if (l2 > len + 1) { putLit(w, (unsigned char)d[i]); i++; len = l2; dist = d2; }
            else { goto emit_inserted; }
        }
        if (len >= 3) {
            insert(i);
        emit_inserted:
            int ls = 28;
            while (kLenBase[ls] > len) ls--;
            putLit(w, 257 + ls);
            if (kLenExtra[ls]) w.put((uint32_t)(len - kLenBase[ls]), kLenExtra[ls]);
            int ds = 29;
            while (kDistBase[ds] > dist) ds--;
            w.putRev((uint32_t)ds, 5);
            if (kDistExtra[ds]) w.put((uint32_t)(dist - kDistBase[ds]), kDistExtra[ds]);
            for (size_t k = 1; k < len; k++) insert(i + k);
            i += len;
        } else {
            insert(i);
            putLit(w, (unsigned char)d[i]);
            i++;
        }
    }
    putLit(w, 256);
    w.flush();
    return w.out;
}

int levelArg(Interp& I, const Args& a, size_t pos) {
    Value v = argOrKw(a, pos, "level", Value::integer(6));
    if (!v.isInt() || v.i < -1 || v.i > 9) I.raise("ValueError", "poziom kompresji musi być liczbą od 0 do 9");
    return v.i < 0 ? 6 : (int)v.i;
}
void put32(std::string& o, uint32_t v) { for (int k = 0; k < 4; k++) o += (char)((v >> (8 * k)) & 255); }
void put16(std::string& o, uint32_t v) { o += (char)(v & 255); o += (char)((v >> 8) & 255); }
uint32_t rd32(const std::string& d, size_t at) { return (unsigned char)d[at] | ((uint32_t)(unsigned char)d[at + 1] << 8) | ((uint32_t)(unsigned char)d[at + 2] << 16) | ((uint32_t)(unsigned char)d[at + 3] << 24); }
uint32_t rd16(const std::string& d, size_t at) { return (unsigned char)d[at] | ((uint32_t)(unsigned char)d[at + 1] << 8); }

// ---------------------------------------------------------------- zlib
std::string zlibCompress(const std::string& d, int level) {
    std::string o = "\x78\x9c";
    o += deflateRaw(d, level);
    uint32_t ad = adler32Of(d);
    for (int k = 3; k >= 0; k--) o += (char)((ad >> (8 * k)) & 255);
    return o;
}
std::string zlibDecompress(Interp& I, const std::string& d) {
    if (d.size() < 6 || (d[0] & 15) != 8 || (((unsigned char)d[0] << 8) | (unsigned char)d[1]) % 31 != 0) I.raise("ValueError", "zlib: nieprawidłowy nagłówek danych");
    std::string out;
    size_t used = 0;
    if (!inflateRaw(d, 2, out, &used)) I.raise("ValueError", "zlib: uszkodzone dane");
    if (2 + used + 4 <= d.size()) {
        uint32_t want = 0;
        for (int k = 0; k < 4; k++) want = (want << 8) | (unsigned char)d[2 + used + (size_t)k];
        if (want != adler32Of(out)) I.raise("ValueError", "zlib: błędna suma kontrolna");
    }
    return out;
}
Value zCompress(Interp& I, Value, Args& a) { argCount(I, a, 1, 2, "compress"); return mkBytes(zlibCompress(dataOf(I, a.pos[0], "compress"), levelArg(I, a, 1))); }
Value zDecompress(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "decompress"); return mkBytes(zlibDecompress(I, dataOf(I, a.pos[0], "decompress"))); }
Value zCrc32(Interp& I, Value, Args& a) { argCount(I, a, 1, 2, "crc32"); return Value::integer(crc32Of(dataOf(I, a.pos[0], "crc32"), a.pos.size() > 1 ? (uint32_t)argInt(I, a, 1, "crc32") : 0)); }
Value zAdler32(Interp& I, Value, Args& a) { argCount(I, a, 1, 2, "adler32"); return Value::integer(adler32Of(dataOf(I, a.pos[0], "adler32"), a.pos.size() > 1 ? (uint32_t)argInt(I, a, 1, "adler32") : 1)); }

// ---------------------------------------------------------------- gzip
std::string gzipCompress(const std::string& d, int level) {
    std::string o("\x1f\x8b\x08\x00", 4);
    put32(o, (uint32_t)std::time(nullptr));
    o += (char)(level >= 9 ? 2 : 0);
    o += (char)255;
    o += deflateRaw(d, level);
    put32(o, crc32Of(d));
    put32(o, (uint32_t)d.size());
    return o;
}
std::string gzipDecompress(Interp& I, const std::string& d) {
    std::string all;
    size_t at = 0;
    while (at < d.size()) {   // plik może zawierać kilka sklejonych strumieni
        if (d.size() - at < 18 || (unsigned char)d[at] != 0x1f || (unsigned char)d[at + 1] != 0x8b || d[at + 2] != 8) {
            if (at == 0) I.raise("ValueError", "gzip: to nie są dane w formacie gzip");
            break;
        }
        int flags = (unsigned char)d[at + 3];
        size_t p = at + 10;
        if (flags & 4) { if (p + 2 > d.size()) I.raise("ValueError", "gzip: uszkodzony nagłówek"); p += 2 + rd16(d, p); }
        if (flags & 8) { while (p < d.size() && d[p]) p++; p++; }
        if (flags & 16) { while (p < d.size() && d[p]) p++; p++; }
        if (flags & 2) p += 2;
        if (p >= d.size()) I.raise("ValueError", "gzip: uszkodzony nagłówek");
        std::string out;
        size_t used = 0;
        if (!inflateRaw(d, p, out, &used)) I.raise("ValueError", "gzip: uszkodzone dane");
        p += used;
        if (p + 8 > d.size()) I.raise("ValueError", "gzip: brak sumy kontrolnej (plik obcięty)");
        if (rd32(d, p) != crc32Of(out)) I.raise("ValueError", "gzip: błędna suma kontrolna");
        all += out;
        at = p + 8;
    }
    return all;
}
std::string readBinary(Interp& I, const std::string& path, const char* what) {
    std::FILE* f = openFileUtf8(path, "rb");
    if (!f) I.raise("FileNotFoundError", std::string(what) + ": nie można otworzyć pliku '" + path + "'");
    std::string d;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) d.append(buf, n);
    std::fclose(f);
    return d;
}
void writeBinary(Interp& I, const std::string& path, const std::string& d, const char* what) {
    if (!writeAllFile(path, d)) I.raise("OSError", std::string(what) + ": nie można zapisać pliku '" + path + "'");
}
Value gCompress(Interp& I, Value, Args& a) { argCount(I, a, 1, 2, "compress"); return mkBytes(gzipCompress(dataOf(I, a.pos[0], "compress"), levelArg(I, a, 1))); }
Value gDecompress(Interp& I, Value, Args& a) { argCount(I, a, 1, 1, "decompress"); return mkBytes(gzipDecompress(I, dataOf(I, a.pos[0], "decompress"))); }
ClassObj* g_gzCls;
// gzip.open(ścieżka, tryb = "rb"): tryby rb / wb / rt / wt (tekst w UTF-8); całość buforowana w pamięci
Value gOpen(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 2, "open");
    std::string mode = strOf(I, argOrKw(a, 1, "mode", mkStr("rb")));
    Value f = newInst(I, g_gzCls);
    F(f, "name") = mkStr(strOf(I, a.pos[0]));
    F(f, "__tryb__") = mkStr(mode);
    F(f, "__poziom__") = Value::integer(levelArg(I, a, 9));
    F(f, "__otwarty__") = Value::boolean(true);
    bool rd = mode.find('r') != std::string::npos;
    F(f, "__dane__") = mkBytes(rd ? gzipDecompress(I, readBinary(I, strOf(I, a.pos[0]), "gzip.open()")) : std::string());
    F(f, "__poz__") = Value::integer(0);
    return f;
}
Value gzRead(Interp& I, Value self, Args& a) {
    const std::string& d = as<BytesObj>(F(self, "__dane__"))->data;
    Value& pos = F(self, "__poz__");
    size_t n = a.pos.empty() || a.pos[0].isNone() || a.pos[0].i < 0 ? d.size() : (size_t)a.pos[0].i;
    std::string part = d.substr((size_t)pos.i, n);
    pos.i += (int64_t)part.size();
    bool text = as<StrObj>(F(self, "__tryb__"))->s.find('t') != std::string::npos;
    (void)I;
    return text ? mkStr(part) : mkBytes(part);
}
Value gzWrite(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "write");
    if (as<StrObj>(F(self, "__tryb__"))->s.find('w') == std::string::npos) I.raise("OSError", "plik gzip otwarty tylko do odczytu");
    const std::string& d = dataOf(I, a.pos[0], "write");
    as<BytesObj>(F(self, "__dane__"))->data += d;
    return Value::integer((int64_t)d.size());
}
Value gzClose(Interp& I, Value self, Args&) {
    if (!F(self, "__otwarty__").b) return Value();
    F(self, "__otwarty__") = Value::boolean(false);
    if (as<StrObj>(F(self, "__tryb__"))->s.find('w') != std::string::npos)
        writeBinary(I, as<StrObj>(F(self, "name"))->s, gzipCompress(as<BytesObj>(F(self, "__dane__"))->data, (int)F(self, "__poziom__").i), "gzip");
    return Value();
}
Value gzEnter(Interp&, Value self, Args&) { return self; }
Value gzExit(Interp& I, Value self, Args& a) { gzClose(I, self, a); return Value::boolean(false); }

// ---------------------------------------------------------------- zipfile
ClassObj *g_zipCls, *g_zipInfoCls;
struct ZipEntry { std::string name; uint32_t crc, csize, usize, offset, method, dosTime; };
ZipEntry entryOf(const Value& info) {
    ZipEntry e;
    e.name = as<StrObj>(F(info, "filename"))->s;
    e.crc = (uint32_t)F(info, "CRC").i; e.csize = (uint32_t)F(info, "compress_size").i; e.usize = (uint32_t)F(info, "file_size").i;
    e.offset = (uint32_t)F(info, "header_offset").i; e.method = (uint32_t)F(info, "compress_type").i; e.dosTime = (uint32_t)F(info, "__czas__").i;
    return e;
}
Value infoOf(Interp& I, const ZipEntry& e) {
    Value v = newInst(I, g_zipInfoCls);
    F(v, "filename") = mkStr(e.name);
    F(v, "CRC") = Value::integer(e.crc); F(v, "compress_size") = Value::integer(e.csize); F(v, "file_size") = Value::integer(e.usize);
    F(v, "header_offset") = Value::integer(e.offset); F(v, "compress_type") = Value::integer(e.method); F(v, "__czas__") = Value::integer(e.dosTime);
    return v;
}
uint32_t dosNow() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return ((uint32_t)(tm.tm_year - 80) << 25) | ((uint32_t)(tm.tm_mon + 1) << 21) | ((uint32_t)tm.tm_mday << 16) | ((uint32_t)tm.tm_hour << 11) | ((uint32_t)tm.tm_min << 5) | (uint32_t)(tm.tm_sec / 2);
}
std::vector<Value>& zipInfos(const Value& z) { return as<ListObj>(F(z, "__wpisy__"))->items; }
std::string& zipData(const Value& z) { return as<BytesObj>(F(z, "__dane__"))->data; }
void zipNeedOpen(Interp& I, const Value& z) { if (!F(z, "__otwarty__").b) I.raise("ValueError", "archiwum ZIP jest zamknięte"); }
void zipParse(Interp& I, const Value& z) {
    const std::string& d = zipData(z);
    if (d.size() < 22) I.raise("ValueError", "zipfile: to nie jest archiwum ZIP");
    size_t eocd = std::string::npos;
    for (size_t p = d.size() - 22;; p--) {
        if (rd32(d, p) == 0x06054b50) { eocd = p; break; }
        if (p == 0 || d.size() - p > 22 + 65535) break;
    }
    if (eocd == std::string::npos) I.raise("ValueError", "zipfile: to nie jest archiwum ZIP (brak katalogu centralnego)");
    uint32_t count = rd16(d, eocd + 10), cdOff = rd32(d, eocd + 16);
    size_t p = cdOff;
    for (uint32_t k = 0; k < count; k++) {
        if (p + 46 > d.size() || rd32(d, p) != 0x02014b50) I.raise("ValueError", "zipfile: uszkodzony katalog centralny");
        ZipEntry e;
        e.method = rd16(d, p + 10); e.dosTime = (rd16(d, p + 14) << 16) | rd16(d, p + 12);
        e.crc = rd32(d, p + 16); e.csize = rd32(d, p + 20); e.usize = rd32(d, p + 24);
        uint32_t nl = rd16(d, p + 28), el = rd16(d, p + 30), cl = rd16(d, p + 32);
        e.offset = rd32(d, p + 42);
        if (p + 46 + nl > d.size()) I.raise("ValueError", "zipfile: uszkodzony katalog centralny");
        e.name = d.substr(p + 46, nl);
        zipInfos(z).push_back(infoOf(I, e));
        p += 46 + nl + el + cl;
    }
    F(z, "__koniec__") = Value::integer((int64_t)cdOff);   // tryb "a": nowe wpisy nadpisują stary katalog centralny
}
// ZipFile(ścieżka, tryb = "r"): "r" odczyt, "w" nowe archiwum, "a" dopisywanie
Value zipCtor(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 3, "ZipFile");
    std::string path = strOf(I, a.pos[0]), mode = strOf(I, argOrKw(a, 1, "mode", mkStr("r")));
    if (mode != "r" && mode != "w" && mode != "a") I.raise("ValueError", "ZipFile(): tryb musi być 'r', 'w' albo 'a'");
    Value z = newInst(I, g_zipCls);
    F(z, "filename") = mkStr(path);
    F(z, "mode") = mkStr(mode);
    F(z, "__wpisy__") = mkList();
    F(z, "__dane__") = mkBytes("");
    F(z, "__otwarty__") = Value::boolean(true);
    F(z, "__zmieniony__") = Value::boolean(mode == "w");
    F(z, "__koniec__") = Value::integer(0);
    F(z, "__poziom__") = Value::integer(levelArg(I, a, 9));
    Value comp = argOrKw(a, 2, "compression", Value::integer(8));
    F(z, "compression") = Value::integer(comp.isNone() ? 8 : comp.i);
    std::error_code ec;
    bool exists = fs::exists(fs::u8path(path), ec);
    if (mode == "r" || (mode == "a" && exists)) {
        zipData(z) = readBinary(I, path, "ZipFile()");
        zipParse(I, z);
        if (mode == "a") zipData(z).resize((size_t)F(z, "__koniec__").i);
    }
    return z;
}
Value zipFind(Interp& I, const Value& z, const std::string& name) {
    for (auto& v : zipInfos(z)) if (as<StrObj>(F(v, "filename"))->s == name) return v;
    I.raise("KeyError", "w archiwum nie ma pliku '" + name + "'");
}
std::string zipReadEntry(Interp& I, const Value& z, const ZipEntry& e) {
    const std::string& d = zipData(z);
    if ((size_t)e.offset + 30 > d.size() || rd32(d, e.offset) != 0x04034b50) I.raise("ValueError", "zipfile: uszkodzony nagłówek pliku '" + e.name + "'");
    size_t start = (size_t)e.offset + 30 + rd16(d, e.offset + 26) + rd16(d, e.offset + 28);
    if (start + e.csize > d.size()) I.raise("ValueError", "zipfile: dane pliku '" + e.name + "' są obcięte");
    std::string out;
    if (e.method == 0) out = d.substr(start, e.csize);
    else if (e.method == 8) { if (!inflateRaw(d.substr(start, e.csize), 0, out)) I.raise("ValueError", "zipfile: uszkodzone dane pliku '" + e.name + "'"); }
    else I.raise("NotImplementedError", "zipfile: metoda kompresji " + std::to_string(e.method) + " nie jest obsługiwana");
    if (crc32Of(out) != e.crc) I.raise("ValueError", "zipfile: błędna suma kontrolna pliku '" + e.name + "'");
    return out;
}
Value zipNamelist(Interp& I, Value self, Args&) {
    zipNeedOpen(I, self);
    std::vector<Value> names;
    for (auto& v : zipInfos(self)) names.push_back(F(v, "filename"));
    return mkList(names);
}
Value zipInfolist(Interp& I, Value self, Args&) { zipNeedOpen(I, self); return mkList(zipInfos(self)); }
Value zipRead(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 1, "read");
    zipNeedOpen(I, self);
    std::string name = isKind(a.pos[0], Kind::Instance) ? as<StrObj>(F(a.pos[0], "filename"))->s : strOf(I, a.pos[0]);
    return mkBytes(zipReadEntry(I, self, entryOf(zipFind(I, self, name))));
}
void zipAdd(Interp& I, const Value& z, const std::string& name, const std::string& content, bool store) {
    zipNeedOpen(I, z);
    if (as<StrObj>(F(z, "mode"))->s == "r") I.raise("OSError", "archiwum otwarte tylko do odczytu");
    ZipEntry e;
    e.name = name;
    for (auto& c : e.name) if (c == '\\') c = '/';
    if (F(z, "compression").i == 0) store = true;
    std::string comp = store ? content : deflateRaw(content, (int)F(z, "__poziom__").i);
    if (!store && comp.size() >= content.size()) { comp = content; store = true; }
    e.method = store ? 0 : 8;
    e.crc = crc32Of(content); e.csize = (uint32_t)comp.size(); e.usize = (uint32_t)content.size(); e.dosTime = dosNow();
    std::string& d = zipData(z);
    e.offset = (uint32_t)d.size();
    put32(d, 0x04034b50); put16(d, 20); put16(d, 0x0800); put16(d, e.method); put16(d, e.dosTime & 0xffff); put16(d, e.dosTime >> 16);
    put32(d, e.crc); put32(d, e.csize); put32(d, e.usize); put16(d, (uint32_t)e.name.size()); put16(d, 0);
    d += e.name;
    d += comp;
    auto& infos = zipInfos(z);
    for (size_t i = 0; i < infos.size(); i++) if (as<StrObj>(F(infos[i], "filename"))->s == e.name) { infos.erase(infos.begin() + (std::ptrdiff_t)i); break; }
    infos.push_back(infoOf(I, e));
    F(z, "__zmieniony__") = Value::boolean(true);
}
Value zipWritestr(Interp& I, Value self, Args& a) { argCount(I, a, 2, 2, "writestr"); zipAdd(I, self, strOf(I, a.pos[0]), dataOf(I, a.pos[1], "writestr"), false); return Value(); }
Value zipWrite(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 2, "write");
    std::string path = strOf(I, a.pos[0]);
    Value arc = argOrKw(a, 1, "arcname");
    std::string name = arc.isNone() ? path : strOf(I, arc);
    while (!name.empty() && (name[0] == '/' || name[0] == '\\' || name[0] == '.') && (name.size() < 2 || name[0] != '.' || name[1] == '/' || name[1] == '\\')) name.erase(0, 1);
    std::error_code ec;
    if (fs::is_directory(fs::u8path(path), ec)) {   // katalog: rekurencyjnie
        for (auto& ent : fs::recursive_directory_iterator(fs::u8path(path), ec)) {
            if (!ent.is_regular_file()) continue;
            auto rel = ent.path().lexically_relative(fs::u8path(path)).generic_u8string();
            auto full = ent.path().u8string();
            zipAdd(I, self, name + "/" + std::string(rel.begin(), rel.end()), readBinary(I, std::string(full.begin(), full.end()), "ZipFile.write()"), false);
        }
        return Value();
    }
    zipAdd(I, self, name, readBinary(I, path, "ZipFile.write()"), false);
    return Value();
}
std::string safeTarget(Interp& I, const std::string& dir, const std::string& name) {
    fs::path rel = fs::u8path(name).lexically_normal();
    auto rs = rel.generic_u8string();
    std::string r(rs.begin(), rs.end());
    if (rel.is_absolute() || r.rfind("..", 0) == 0 || r.find(':') != std::string::npos) I.raise("ValueError", "zipfile: niebezpieczna ścieżka w archiwum: '" + name + "'");
    auto full = (fs::u8path(dir) / rel).u8string();
    return std::string(full.begin(), full.end());
}
void zipExtractOne(Interp& I, const Value& z, const Value& info, const std::string& dir) {
    ZipEntry e = entryOf(info);
    std::string target = safeTarget(I, dir, e.name);
    std::error_code ec;
    if (!e.name.empty() && e.name.back() == '/') { fs::create_directories(fs::u8path(target), ec); return; }
    fs::create_directories(fs::u8path(target).parent_path(), ec);
    writeBinary(I, target, zipReadEntry(I, z, e), "ZipFile.extract()");
}
Value zipExtractall(Interp& I, Value self, Args& a) {
    zipNeedOpen(I, self);
    std::string dir = strOf(I, argOrKw(a, 0, "path", mkStr(".")));
    for (auto& v : zipInfos(self)) zipExtractOne(I, self, v, dir);
    return Value();
}
Value zipExtract(Interp& I, Value self, Args& a) {
    argCount(I, a, 1, 2, "extract");
    zipNeedOpen(I, self);
    std::string dir = strOf(I, argOrKw(a, 1, "path", mkStr(".")));
    Value info = zipFind(I, self, strOf(I, a.pos[0]));
    zipExtractOne(I, self, info, dir);
    return mkStr(safeTarget(I, dir, strOf(I, a.pos[0])));
}
Value zipClose(Interp& I, Value self, Args&) {
    if (!F(self, "__otwarty__").b) return Value();
    F(self, "__otwarty__") = Value::boolean(false);
    if (!F(self, "__zmieniony__").b) return Value();
    std::string d = zipData(self);
    uint32_t cdStart = (uint32_t)d.size();
    for (auto& v : zipInfos(self)) {
        ZipEntry e = entryOf(v);
        put32(d, 0x02014b50); put16(d, 20); put16(d, 20); put16(d, 0x0800); put16(d, e.method); put16(d, e.dosTime & 0xffff); put16(d, e.dosTime >> 16);
        put32(d, e.crc); put32(d, e.csize); put32(d, e.usize); put16(d, (uint32_t)e.name.size()); put16(d, 0); put16(d, 0); put16(d, 0); put16(d, 0);
        put32(d, 0); put32(d, e.offset);
        d += e.name;
    }
    uint32_t cdSize = (uint32_t)d.size() - cdStart, count = (uint32_t)zipInfos(self).size();
    put32(d, 0x06054b50); put16(d, 0); put16(d, 0); put16(d, count); put16(d, count); put32(d, cdSize); put32(d, cdStart); put16(d, 0);
    writeBinary(I, as<StrObj>(F(self, "filename"))->s, d, "ZipFile");
    return Value();
}
Value zipEnter(Interp&, Value self, Args&) { return self; }
Value zipExit(Interp& I, Value self, Args& a) { zipClose(I, self, a); return Value::boolean(false); }
Value zipIsZip(Interp& I, Value, Args& a) {
    argCount(I, a, 1, 1, "is_zipfile");
    std::FILE* f = openFileUtf8(strOf(I, a.pos[0]), "rb");
    if (!f) return Value::boolean(false);
    unsigned char sig[4] = {0, 0, 0, 0};
    size_t n = std::fread(sig, 1, 4, f);
    std::fclose(f);
    return Value::boolean(n == 4 && sig[0] == 'P' && sig[1] == 'K' && (sig[2] == 3 || sig[2] == 5) && (sig[3] == 4 || sig[3] == 6));
}

} // namespace

Value compressModule(Interp& I, const std::string& name) {
    if (name == "zlib") {
        return module("zlib", {{"compress", fn("compress", zCompress)}, {"decompress", fn("decompress", zDecompress)},
                               {"crc32", fn("crc32", zCrc32)}, {"adler32", fn("adler32", zAdler32)}});
    }
    if (name == "gzip") {
        if (!g_gzCls) g_gzCls = nativeClass(I, "GzipFile", nullptr, {{"read", gzRead}, {"write", gzWrite}, {"close", gzClose}, {"__enter__", gzEnter}, {"__exit__", gzExit}});
        return module("gzip", {{"compress", fn("compress", gCompress)}, {"decompress", fn("decompress", gDecompress)}, {"open", fn("open", gOpen)}});
    }
    if (name == "zipfile") {
        if (!g_zipCls) {
            g_zipInfoCls = nativeClass(I, "ZipInfo", nullptr, {});
            g_zipCls = nativeClass(I, "ZipFile", zipCtor, {{"namelist", zipNamelist}, {"infolist", zipInfolist}, {"read", zipRead},
                                                           {"writestr", zipWritestr}, {"write", zipWrite}, {"extractall", zipExtractall},
                                                           {"extract", zipExtract}, {"close", zipClose}, {"__enter__", zipEnter}, {"__exit__", zipExit}});
        }
        return module("zipfile", {{"ZipFile", classVal(I, g_zipCls)}, {"is_zipfile", fn("is_zipfile", zipIsZip)},
                                  {"ZIP_STORED", Value::integer(0)}, {"ZIP_DEFLATED", Value::integer(8)}});
    }
    return Value();
}

} // namespace ax
