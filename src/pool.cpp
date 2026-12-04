// Axiom — Parallel Runtime: stała pula wątków z kolejkami fragmentów i podkradaniem pracy.
// Wątki powstają przy pierwszym użyciu i czekają na zmiennej warunkowej. Zadanie (parallelFor) dzieli
// zakres na fragmenty rozłożone po kolejkach wątków; wątek bierze fragmenty z przodu własnej kolejki,
// a gdy ta się opróżni — z tyłu kolejek innych wątków (work stealing). Wywołujący wątek pracuje jak
// pozostałe i wraca, gdy wszystkie fragmenty są gotowe.
#include "pool.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ax::pool {

namespace {

struct Range { int64_t k0, k1; int chunk; };

struct Queue {
    std::mutex m;
    std::deque<Range> q;
    bool popFront(Range& r) { std::lock_guard<std::mutex> g(m); if (q.empty()) return false; r = q.front(); q.pop_front(); return true; }
    bool popBack(Range& r) { std::lock_guard<std::mutex> g(m); if (q.empty()) return false; r = q.back(); q.pop_back(); return true; }
};

struct Job {
    const std::function<void(int64_t, int64_t, int)>* body = nullptr;
    std::vector<std::unique_ptr<Queue>> queues;
    std::atomic<int64_t> remaining{0};
};

thread_local bool t_inPool = false;

struct Pool {
    std::mutex m;
    std::condition_variable cv, doneCv;
    std::vector<std::thread> threads;
    int wanted = 0;
    uint64_t generation = 0;
    Job* job = nullptr;
    int active = 0;                      // wątki pomocnicze pracujące nad bieżącym zadaniem
    bool stop = false;
    std::mutex submit;                   // jedno zadanie naraz (kolejne czekają)
    std::atomic<int64_t> jobs{0}, chunks{0}, steals{0};

    Pool() {
        int n = (int)std::thread::hardware_concurrency();
        if (const char* e = std::getenv("AXIOM_THREADS")) { int v = std::atoi(e); if (v > 0) n = v; }
        wanted = std::clamp(n, 1, 256);
    }
    ~Pool() {
        { std::lock_guard<std::mutex> g(m); stop = true; }
        cv.notify_all();
        for (auto& t : threads) if (t.joinable()) t.detach();   // proces się kończy: nie czekamy na wątki
    }

    void work(Job& j, int self) {
        Range r;
        int nq = (int)j.queues.size();
        if (nq == 0) return;
        self %= nq;   // zadanie może mieć mniej kolejek niż wątków (mało fragmentów)
        for (;;) {
            bool got = j.queues[(size_t)self]->popFront(r);
            if (!got) {
                for (int d = 1; d < nq && !got; d++) {
                    got = j.queues[(size_t)((self + d) % nq)]->popBack(r);
                    if (got) steals++;
                }
            }
            if (!got) return;
            (*j.body)(r.k0, r.k1, r.chunk);
            chunks++;
            j.remaining.fetch_sub(1);
        }
    }

    void loop(int id) {
        t_inPool = true;
        uint64_t seen = 0;
        for (;;) {
            Job* j;
            {
                std::unique_lock<std::mutex> g(m);
                cv.wait(g, [&] { return stop || (job && generation != seen); });
                if (stop) return;
                seen = generation;
                j = job;
                active++;
            }
            work(*j, id);
            {
                std::lock_guard<std::mutex> g(m);
                active--;
            }
            doneCv.notify_all();
        }
    }

    void ensureThreads() {
        while ((int)threads.size() < wanted - 1) {
            int id = (int)threads.size() + 1;
            threads.emplace_back([this, id] { loop(id); });
        }
    }
};

Pool& P() {
    static Pool* p = new Pool();   // celowo bez niszczenia (wątki mogą żyć do końca procesu)
    return *p;
}

} // namespace

int workers() { return P().wanted; }

void setWorkers(int n) {
    Pool& p = P();
    std::lock_guard<std::mutex> s(p.submit);
    p.wanted = std::clamp(n, 1, 256);   // nadmiarowe wątki pozostają uśpione; brakujące powstaną przy użyciu
}

int chunksFor(int64_t n) {
    if (n <= 1) return 1;
    int64_t c = std::min<int64_t>((int64_t)workers() * 4, kMaxChunks);
    if (workers() == 1) c = 1;
    return (int)std::max<int64_t>(1, std::min(c, n));
}

void parallelFor(int64_t n, int chunks, const std::function<void(int64_t, int64_t, int)>& body) {
    if (n <= 0) return;
    chunks = (int)std::max<int64_t>(1, std::min<int64_t>(chunks, n));
    Pool& p = P();
    if (chunks == 1 || p.wanted <= 1 || t_inPool) {
        int64_t step = (n + chunks - 1) / chunks;
        for (int c = 0; c < chunks; c++) {
            int64_t k0 = c * step, k1 = std::min(n, k0 + step);
            if (k0 < k1) body(k0, k1, c);
        }
        return;
    }
    std::lock_guard<std::mutex> s(p.submit);
    Job j;
    j.body = &body;
    int nw = std::min(p.wanted, chunks);
    for (int w = 0; w < nw; w++) j.queues.push_back(std::make_unique<Queue>());
    int64_t step = (n + chunks - 1) / chunks;
    int64_t count = 0;
    for (int c = 0; c < chunks; c++) {
        int64_t k0 = c * step, k1 = std::min(n, k0 + step);
        if (k0 >= k1) break;
        j.queues[(size_t)(c % nw)]->q.push_back(Range{k0, k1, c});
        count++;
    }
    j.remaining = count;
    p.jobs++;
    {
        std::lock_guard<std::mutex> g(p.m);
        p.ensureThreads();
        p.job = &j;
        p.generation++;
    }
    p.cv.notify_all();
    t_inPool = true;
    p.work(j, 0);
    t_inPool = false;
    // czekamy na fragmenty w toku i na wyjście wątków z zadania (Job żyje na stosie)
    std::unique_lock<std::mutex> g(p.m);
    p.doneCv.wait(g, [&] { return j.remaining.load() == 0 && p.active == 0; });
    p.job = nullptr;
}

Stats stats() {
    Pool& p = P();
    return Stats{p.jobs.load(), p.chunks.load(), p.steals.load()};
}

} // namespace ax::pool
