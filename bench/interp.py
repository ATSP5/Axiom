"""Te same obliczenia co w interp.ax, dla CPythona."""
import time


def float_loop():
    s = 0.0
    for i in range(1, 600001):
        s += 1.0 / (i * i)
    return round(s, 9)


def int_loop():
    i = 0
    s = 0
    while i < 500000:
        if i % 3 == 0:
            s += i
        else:
            s -= 1
        i += 1
    return s


def fib(n):
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)


def calls():
    return fib(22)


def fib_t(n: int) -> int:
    if n < 2:
        return n
    return fib_t(n - 1) + fib_t(n - 2)


def typed_calls():
    return fib_t(22)


def sieve():
    n = 200000
    p = [True] * (n + 1)
    p[0] = False
    p[1] = False
    i = 2
    while i * i <= n:
        if p[i]:
            for j in range(i * i, n + 1, i):
                p[j] = False
        i += 1
    c = 0
    for x in p:
        if x:
            c += 1
    return c


def dicts():
    d = {}
    for i in range(0, 150000):
        k = i % 1000
        d[k] = d.get(k, 0) + i
    t = 0
    for k in d:
        t += d[k]
    return t


def strings():
    parts = []
    for i in range(0, 60000):
        parts.append(str(i) + "x")
    s = "-".join(parts)
    words = {}
    for w in s.split("-"):
        words[w] = len(w)
    return len(s) + len(words)


class Vec:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def dot(self, o):
        return self.x * o.x + self.y * o.y

    def move(self, d):
        self.x += d
        self.y -= d


def objects():
    a = Vec(1.0, 2.0)
    b = Vec(3.0, 4.0)
    s = 0.0
    for i in range(0, 60000):
        s += a.dot(b)
        a.move(0.5)
    return s


def matmul():
    n = 45
    a = [[i * j % 7 for j in range(0, n)] for i in range(0, n)]
    b = [[i + j for j in range(0, n)] for i in range(0, n)]
    c = [[0] * n for i in range(0, n)]
    for i in range(0, n):
        for j in range(0, n):
            s = 0
            for k in range(0, n):
                s += a[i][k] * b[k][j]
            c[i][j] = s
    return c[n - 1][n - 1]


def functional():
    xs = [(i * 7919) % 100003 for i in range(0, 60000)]
    ys = sorted(xs, key=lambda v: -v)
    f = lambda v: v * 2 + 1
    t = 0
    for y in ys:
        t += f(y)
    return t + ys[0]


for f in [float_loop, int_loop, calls, typed_calls, sieve, dicts, strings, objects, matmul, functional]:
    best = 1e9
    r = None
    for k in range(5):
        t = time.perf_counter()
        r = f()
        best = min(best, time.perf_counter() - t)
    print(f"{f.__name__};{best * 1000:.3f};{r}")
