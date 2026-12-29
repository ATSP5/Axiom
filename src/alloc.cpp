// Axiom — alokator małych bloków zastępujący globalne new / delete. Interpreter tworzy bardzo dużo krótko żyjących
// obiektów do kilkuset bajtów (teksty, wektory, pola), a systemowy malloc jest dla nich kilka razy wolniejszy.
//
// Bloki do 512 bajtów pochodzą z jednego zarezerwowanego zakresu adresów, podzielonego na strony po 64 KB z blokami
// jednego rozmiaru; rozmiar przy zwalnianiu wynika z adresu. Każdy wątek ma własne listy wolnych bloków (bez blokad),
// a kończąc się, oddaje je do wspólnej puli. Większe bloki obsługuje malloc.
// Kompilacja z -DAXIOM_SYSTEM_MALLOC wyłącza alokator (np. dla AddressSanitizer).
#ifndef AXIOM_SYSTEM_MALLOC
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <new>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace {

struct Free { Free* next; };
constexpr size_t kMax = 512, kClasses = kMax / 16 + 1, kPage = 64 * 1024, kRegion = size_t(32) << 30, kPages = kRegion / kPage;

char* g_base = nullptr;             // początek zakresu; nullptr = jeszcze nie ma albo system odmówił
bool g_failed = false;
size_t g_used = 0;                  // rozdane strony
uint8_t g_class[kPages];            // rozmiar bloków strony (w jednostkach 16 bajtów)
Free* g_shared[kClasses];           // bloki po zakończonych wątkach
std::mutex g_lock;

thread_local Free* t_lists[kClasses];

struct ThreadEnd {                  // tworzony przy pierwszym uzupełnieniu listy w wątku
    bool used = false;
    ~ThreadEnd() {
        std::lock_guard<std::mutex> l(g_lock);
        for (size_t c = 1; c < kClasses; c++) {
            Free* f = t_lists[c];
            if (!f) continue;
            t_lists[c] = nullptr;
            Free* last = f;
            while (last->next) last = last->next;
            last->next = g_shared[c];
            g_shared[c] = f;
        }
    }
};
thread_local ThreadEnd t_end;

char* newPage() {                   // wywoływane pod blokadą
    if (g_failed || g_used >= kPages) return nullptr;
    if (!g_base) {
#ifdef _WIN32
        g_base = static_cast<char*>(VirtualAlloc(nullptr, kRegion, MEM_RESERVE, PAGE_READWRITE));
#else
        void* p = mmap(nullptr, kRegion, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        g_base = p == MAP_FAILED ? nullptr : static_cast<char*>(p);
#endif
        if (!g_base) { g_failed = true; return nullptr; }
    }
    char* page = g_base + g_used * kPage;
#ifdef _WIN32
    if (!VirtualAlloc(page, kPage, MEM_COMMIT, PAGE_READWRITE)) return nullptr;
#endif
    g_used++;
    return page;
}

void* refill(size_t c) {
    t_end.used = true;
    std::lock_guard<std::mutex> l(g_lock);
    if (Free* f = g_shared[c]) {
        g_shared[c] = nullptr;
        t_lists[c] = f->next;
        return f;
    }
    char* page = newPage();
    if (!page) return nullptr;
    g_class[(size_t)(page - g_base) / kPage] = (uint8_t)c;
    const size_t sz = c * 16, n = kPage / sz;
    Free* head = nullptr;
    for (size_t i = n; i-- > 1;) {
        auto* f = reinterpret_cast<Free*>(page + i * sz);
        f->next = head;
        head = f;
    }
    t_lists[c] = head;
    return page;
}

void* bigAlloc(size_t n) {
    for (;;) {
        if (void* p = std::malloc(n ? n : 1)) return p;
        std::new_handler h = std::get_new_handler();
        if (!h) throw std::bad_alloc();
        h();
    }
}

inline void* allocate(size_t n) {
    if (n <= kMax) {
        const size_t c = n ? (n + 15) / 16 : 1;
        if (Free* f = t_lists[c]) { t_lists[c] = f->next; return f; }
        if (void* p = refill(c)) return p;
    }
    return bigAlloc(n);
}

inline void release(void* p) {
    const size_t off = (size_t)(static_cast<char*>(p) - g_base);
    if (g_base && off < kRegion) {
        const size_t c = g_class[off / kPage];
        auto* f = static_cast<Free*>(p);
        f->next = t_lists[c];
        t_lists[c] = f;
        return;
    }
    std::free(p);
}

} // namespace

void* operator new(size_t n) { return allocate(n); }
void* operator new[](size_t n) { return allocate(n); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { try { return allocate(n); } catch (...) { return nullptr; } }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { try { return allocate(n); } catch (...) { return nullptr; } }
void operator delete(void* p) noexcept { if (p) release(p); }
void operator delete[](void* p) noexcept { if (p) release(p); }
void operator delete(void* p, size_t) noexcept { if (p) release(p); }
void operator delete[](void* p, size_t) noexcept { if (p) release(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { if (p) release(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { if (p) release(p); }
#endif
