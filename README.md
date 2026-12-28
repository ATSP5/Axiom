# Axiom

**English** | [Polski](README.pl.md)

A scripting language with Python's ergonomics and C#-style syntax: braces, semicolons, generics, LINQ,
and built-in matrices. Typed numeric functions marked `@jit` are compiled to native code.

> **Status: early (0.2).** Programs run in a tree-walking interpreter with roughly CPython's speed; only
> `@jit` / `@aot` / `@parallel` functions run natively, and `@cuda` kernels
> run on NVIDIA cards. The syntax may change.

```axiom
struct Person { name: str; age: int; }

class Counter {
    count: int = 0;
    con(start: int) { this.count = start; }        # constructor
    met(int) next() { count += 1; return count; }  # fields work without `this.`
}

fun(T) largest<T>(items: List<T>) {
    best = items[0];
    for x in items { if x > best { best = x; } }
    return best;
}

people = [Person("Ann", 34), Person("Bob", 15), Person("Cid", 52)];
adults = from p in people
         where p.age >= 18
         orderby p.name
         select p.name;
print(adults.to_list(), largest([3, 9, 4]), Counter(41).next());   # ['Ann', 'Cid'] 9 42

A = mat[2, 1; 1, 3];
b = mat[3; 5];
print(solve(A, b));                                # solves A * x = b

async fun fetch(id: int) { return id * 10; }
tasks = [spawn fetch(i) for i in 1 to 3];
print(await gather(*tasks));                       # [10, 20, 30]

test "largest picks the maximum" { assert(largest([1, 5, 2]) == 5); }
```

## What it offers

- **Familiar syntax.** Blocks use `{ }` and statements end with `;`, so indentation has no meaning.
  Comprehensions, f-strings, keyword arguments and decorators work much as they do in Python.
- **Types checked at run time.** Annotations, generics with constraints, overloading, properties,
  `private` / `readonly`, interfaces, records and pattern matching.
- **Visible dependencies.** A function that reaches the network, a database, files, processes, environment
  variables or C code must say so: `fun fetch(url: str) needs net { ... }`.
- **Ownership checked before the program runs.** Parameters are read-only unless marked `mut`; `move` hands a
  value over, and using it afterwards is an error.
- **Property tests.** `test "..." (xs: List<int>) { ... }` runs on random data and shrinks a failure to a
  minimal example.
- **Numerics built in.** `Matrix` literals, `solve`, decompositions, FFT, ODE solvers, optimization,
  statistics, and SVG/HTML plots, without extra packages.
- **GPU kernels.** `@cuda` compiles a typed function for an NVIDIA card. It never falls back to the CPU.
- **Migration tools.** `axiom migrate` converts Python and MATLAB/Octave files and reports the places that
  need manual work.
- **Tooling in one executable.** Tests with coverage, formatter, linter, profiler, documentation generator,
  package manager, language server and debugger.
- **C interop.** Call C libraries with `extern "C" from "..."` or `import c "header.h"`.

## Quick start

**Windows** (Visual Studio 2022 or 2026 with "Desktop development with C++"):

```powershell
.\build.bat
.\bin\axiom.exe examples\hello.ax
.\bin\axiom.exe                       # interactive console
```

**Linux and macOS** (CMake 3.16+ and a C++20 compiler):

```sh
cmake -B build && cmake --build build
./bin/axiom examples/hello.ax
```

There are no prebuilt binaries yet. Messages are in English; `--lang=pl` or `AXIOM_LANG=pl` switches them to Polish.

Next: the [language guide](docs/spec.en.md) and the [examples](#examples).

## Checks before running

Every module is checked before its first statement runs. All findings are errors:

```axiom
import http;

fun load(url: str) needs net { return http.get(url).text; }
fun report() { return load("https://example.com"); }      # error: add `needs net`

fun add(mut xs: List<int>, x: int) { xs.append(x); }      # may change the caller's list
fun total(xs: List<int>) { xs.append(0); return sum(xs); } # error: xs is only borrowed, add `mut`
fun consume(move xs: List<int>) { return len(xs); }

fun demo() {
    a = [1, 2];
    consume(move a);
    return a;                                             # error: a was moved
}
```

Dependencies are `net`, `db`, `fs`, `proc`, `env` and `ffi`. `axiom needs file.ax` lists them per function, and
`axiom check --fix file.ax` adds missing `needs` and `mut`. The checker also rejects passing one object as `mut`
and as another argument, changing a collection inside the loop that iterates over it, using a closed file or
freed `ffi` memory, and `ffi.alloc` without `ffi.free`.

It follows aliases stored in fields and collections (`box = [xs]; box[0].append(1)` counts as changing `xs`), but
it is not a proof of safety: Axiom is dynamically typed, and unclear cases are not reported. Methods called on objects of unknown type are checked for `needs` at run
time (`NeedsError`). Console output, time and random numbers are not tracked.

```axiom
test "sorting keeps the length" (xs: List<int>) { assert(len(sorted(xs)) == len(xs)); }
test "division" (a: int, b: int in 1 to 100) where a > b { assert(a // b >= 1); }
```

`axiom test` runs each property 100 times (`--trials N`). Data are the same on every run; change them with
`--seed N` or `--seed random`.

## Performance

`@jit` translates a typed function to C++, compiles it with the system compiler (MSVC `cl` or `c++`) and
caches the result in `.axcache/`. **The machine running the script therefore needs a C++ compiler.** It supports
`bool`, `int`, `float`, `Matrix`, `List<f64>` and `List<int>`; other functions fall back to the interpreter.
`jit_status(f)` tells you which one you got.

```axiom
@jit
fun(f64) basel(n: int) {
    s = 0.0;
    for i in 1 to n { s += 1.0 / (i * i); }
    return s;
}
```

| `basel(5_000_000)` | Time |
|---|---|
| Axiom with `@jit` | 4 ms |
| Axiom interpreter (no `@jit`) | 154–157 ms |
| CPython 3.14 | 295–296 ms |

Best of 5 calls in each of two runs on a Ryzen 9 8940HX under Windows 11, excluding compilation. This is one
small loop that suits Axiom well. Across the 10 programs in [bench/](bench/) the interpreter takes about 1.2×
CPython's time (geometric mean):

| Program | Time vs. CPython | Program | Time vs. CPython |
|---|---|---|---|
| float loop | 0.55× | dictionaries | 1.3× |
| integer loop | 0.8× | strings | 1.3–1.4× |
| sorting, comprehensions | 0.9× | objects | 1.6–2.1× |
| matrix product on lists | 1.2× | recursive calls | 1.9–2.3× |
| prime sieve | 1.3× | | |

Not in that set: generators take about 1.2× CPython's time, properties with a body 1.5–2×, and raising and
catching an exception 2–2.5× (about 0.25 µs). Run it yourself:
`powershell -ExecutionPolicy Bypass -File bench/run.ps1`.

## GPU (NVIDIA CUDA)

```axiom
@cuda
fun add(a: buffer<f32>, b: buffer<f32>, mut c: buffer<f32>, n: int) {
    i = gpu.global_id();
    if i < n { c[i] = a[i] + b[i]; }
}

n = 1000;
a = buffer<f32>([float(i) for i in range(n)]);            # copied to the card
b = buffer<f32>([1.0] * n);
c = buffer<f32>(n);                                       # zeros
await cuda.launch(add, grid = (n + 255) // 256, block = 256)(a, b, c, n);
print(c.to_list()[:3]);                                   # [1.0, 2.0, 3.0]
```

You need an NVIDIA driver and the CUDA Toolkit (its NVRTC library compiles the kernel; no C++ compiler is used).
The compiled kernel is cached in `.axcache/`, and later runs on the same card model need only the driver.
Without a card, launching a kernel or creating a buffer raises `CudaError`; `cuda.is_available()` tells you in
advance.

- Kernels accept numbers, `bool`, `buffer<T>` and `tensor<T, ?, ?>` (`f32`, `f64`, `i32`, `i64`, `u8`), and can call
  other typed functions.
- `gpu` has thread and block ids, `sync_threads()`, `shared<T, N>()` and `atomic_add` / `atomic_min` / `atomic_max`.
- Errors come back as exceptions: an index out of range in a kernel raises `IndexError` at `await`.
- `+ - * /` round exactly as on the CPU. `@cuda(fast = true)` trades that for speed, and `check = false`
  removes index checks.
- `cuda.stream()` runs kernels side by side. Kernels in different streams that share data still run in launch order.
- Several cards: `buffer<f32>(n, device = 1)`, `x.to(1)`, `cuda.stream(device = 1)`. A kernel runs where its data are.
  Tested only with virtual cards (`AXIOM_CUDA_VIRTUAL=2`), not on a machine with two GPUs.

Tensors run the same code on the CPU and on the card:

```axiom
x = tensor.randn<f32>(200_000, 3, device = gpu);          # leave out `device` for the CPU
y = x @ tensor<f32>([2.0, -1.0, 0.5], device = gpu);
print(y.mean(), (y > 0).sum(), x[:10, 0].to_list());
```

They have views, broadcasting, reductions by axis, and shapes in types (`tensor<f32, 3, ?>`, checked at run time).
Mixing devices is an error; nothing is moved or computed elsewhere silently.

See [tensors.ax](examples/tensors.ax), [cuda_reduction.ax](examples/cuda_reduction.ax) and
[cuda_streams.ax](examples/cuda_streams.ax). [cuda.ax](examples/cuda.ax) draws a Mandelbrot set. The same computation at
2048×2048 with up to 1000 iterations took 42 ms on an
RTX 5070 Laptop GPU and 150 ms with `@jit` on all cores of a Ryzen 9 8940HX. Tested only on that card, under Windows.

## Commands

```text
axiom file.ax [arg...]        run a script
axiom check [--fix] file.ax   check syntax, ownership and dependencies without running
axiom needs file.ax           list what each function needs (net, db, fs, ...)
axiom test [file|dir]         run test "..." { } blocks (--filter, --junit, --coverage, --trials, --seed)
axiom fmt [--check] file.ax   format
axiom lint [--fix] file.ax    report common mistakes
axiom prof file.ax            profile
axiom doc file.ax -o doc.md   generate documentation from ## comments
axiom migrate file.py         convert Python (or a MATLAB/Octave .m file)
axiom build file.ax           make a standalone executable (interpreter + script)
axiom new NAME                create a project; see also add, install, update
```

## VS Code

```powershell
powershell -ExecutionPolicy Bypass -File tools\install-vscode.ps1
```

This installs highlighting, completion, go to definition, rename, formatting and a debugger with conditional
breakpoints. The extension looks for `bin\axiom.exe` in the open folder; elsewhere, set `axiom.path`.

## Not there yet

- GPU: queries on the GPU, structs in kernels, and cards from other vendors.
- Bytecode VM and an LLVM JIT for whole programs.
- Interpreted code runs on one thread, including tasks and `.par()` queries. `parallel for` uses several cores
  only inside `@jit` functions.
- Type checking before the program runs.
- Freeing reference cycles, calling Python libraries, and a package registry (dependencies come from paths or git).

The full list is in [docs/implementacja.md](docs/implementacja.md) (Polish).

## Documentation

- [Language guide](docs/spec.en.md)
- [Full specification](docs/spec.md) (Polish; planned features are marked)
- [Grammar](docs/grammar.ebnf)
- [Implementation status](docs/implementacja.md) (Polish)

## Examples

| File | Shows |
|---|---|
| [hello.ax](examples/hello.ax) | a first script |
| [tour.ax](examples/tour.ax) | most of the language in one file |
| [classes.ax](examples/classes.ax), [members.ax](examples/members.ax) | structs, enums, `match`, inheritance; properties, access modifiers, overloading |
| [generics.ax](examples/generics.ax), [linq.ax](examples/linq.ax) | generic types and constraints; queries |
| [generators.ax](examples/generators.ax) | generators, exceptions, properties |
| [ownership.ax](examples/ownership.ax) | `mut`, `move`, `needs` |
| [concurrency.ax](examples/concurrency.ax) | `spawn`, `async` / `await`, channels, timeouts |
| [tests.ax](examples/tests.ax) | tests and property tests |
| [numbers.ax](examples/numbers.ax), [matrices.ax](examples/matrices.ax) | complex numbers, ranges, bytes; linear equations, regression, a plot |
| [native.ax](examples/native.ax) | `@jit`, `parallel for`, `@parallel` |
| [tensors.ax](examples/tensors.ax) | tensors on the CPU and the GPU |
| [cuda.ax](examples/cuda.ax), [cuda_reduction.ax](examples/cuda_reduction.ax), [cuda_streams.ax](examples/cuda_streams.ax) | GPU kernels, shared memory and atomics, streams and several cards |
| [guessing_game.ax](examples/guessing_game.ax) | an interactive game |

## Tests

```powershell
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1
.\bin\axiom.exe test lib
```

## License

[MIT](LICENSE)
