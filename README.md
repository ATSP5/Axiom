# Axiom

**English** | [Polski](README.pl.md)

[![CI](https://github.com/ATSP5/Axiom/actions/workflows/ci.yml/badge.svg)](https://github.com/ATSP5/Axiom/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

**A high-performance scripting language with Python ergonomics and C#-style syntax.**
JIT/AOT compilation through LLVM, GPU kernels through CUDA, concurrency built into the language,
and direct FFI to C/C++. Blocks are delimited by **braces `{ }`** and statements end with a
**semicolon `;`**, as in C#. Indentation and newlines carry no meaning.

```axiom
fun(str) greet(name: str) {
    return f"Hello, {name}!";
}

class Counter {
    count: i32 = 0;
    con(start: i32) { this.count = start; }     # parameter shadows the field -> this.
    met(i32) Next() { return count + 1 }        # return type in parentheses, field without this.
    met Reset() { count = 0; }                  # no return type
}

class Box<T> {                                  # C#-style generics
    value: T;
    con(v: T) { value = v; }
    met(T) get() { return value; }
}

numbers = List<int>();                          # List<T>, Dict<K, V>, Set<T> check element types
numbers.append(Box<int>(5).get());

adults = from p in people
         where p.age >= 18
         orderby p.surname
         select p.name;

for name in adults { print(greet(name)); }
```

And when speed matters, one decorator compiles a function to native code:

```axiom
@jit
fun pi(n: int) {
    s = 0.0;
    parallel for i in 0 to n - 1 reduce(+: s) { x = (i + 0.5) / n; s += 4.0 / (1.0 + x * x); }
    return s / n;
}
print(pi(10_000_000), jit_status(pi));   # 3.14159265358979... native
```

## Highlights

- **Familiar syntax:** Python's expressiveness with C#'s braces, generics, properties and LINQ queries.
- **Native speed on demand:** `@jit` / `@aot` compile to native code through LLVM (or a C++ backend),
  specialised per argument type; anything outside the compiled subset falls back to the interpreter
  with the same result.
- **Parallelism in the language:** `parallel for ... reduce`, `spawn`, `async` / `await`, and a
  work-stealing thread pool.
- **GPU:** `@cuda` kernels and tensors via NVRTC and the CUDA Driver API, emulated on the CPU when
  no GPU is present.
- **Interop:** `import c "math.h"`, `extern "C"`, and `import py "numpy"` for Python modules.
- **Scientific computing:** MATLAB-style matrices (`mat[1, 2; 3, 4]`, `A .* B`, `solve(A, b)`),
  complex numbers, plots.
- **Tooling included:** REPL, test runner, formatter, linter, doc generator, profiler, package
  manager, Python/MATLAB converter, language server and debugger for VS Code.

| Syntax | Meaning |
|---|---|
| `fun name(...) { }`, `fun(T) name(...) { }` | function (static function inside a class) |
| `met name(...) { }`, `met(T) name(...) { }` | method; the object is `this`, fields and methods also work without `this.` |
| `class Box<T>`, `fun f<T: Constraint>(...)` | generic types and functions, `Box<int>(5)`, `f<str>(...)` or inference |
| `List<T>`, `Dict<K, V>`, `Set<T>` | collections that check element types |
| `con(...) { }` | constructor; the base one is called with `super().con(...)` |
| `for i in 1 to 10`, `0 to 100 step 5`, `range(0, n)` | inclusive range (`to`) or Python-style, end excluded (`range`) |
| `x ^ 2`, `a xor b`, `1 << 20` | power (alias `**`), bitwise XOR, bit shift |
| `private x: T`, `static n = 0`, `readonly id: int`, `prop p: T { get; set; }` | access modifiers, static fields, read-only fields, properties |
| `x => x * 2`, `(a, b) => a + b` | C#-style lambdas (also `lambda x => ...`) |
| `3 + 4i`, `b"\x00\xff"`, `0 to 1 step 0.25` | complex numbers, bytes, floating-point ranges |
| `test "description" { assert(...); }` | tests run by `axiom test` |
| `mat[1, 2; 3, 4]`, `A * B`, `A .* B`, `solve(A, b)` | MATLAB-style matrices (0-based indices), plots: `import wykres` |
| `;` | end of statement (optional before `}`) |

## Keywords

### Reserved (cannot be used as variable names)

| Keyword | What it does | Example |
|---|---|---|
| `fun` | defines a function (inside a class, a static function); `fun(T)` gives the result type | `fun(int) sq(x: int) { return x * x; }` |
| `met` | defines a class method; the object is `this` (fields also work without `this.`) | `met Reset() { count = 0; }` |
| `con` | class constructor; the base constructor is called with `super().con(...)` | `con(v: T) { value = v; }` |
| `def` | reserved: the compiler suggests `fun` / `met` / `con` instead | — |
| `class` | class (inheritance, generics, access modifiers) | `class Dog(Animal) { ... }` |
| `struct` | structure: a value type with fields | `struct Point { x: f64; y: f64; }` |
| `enum` | enumeration, also with data (variants) | `enum Result<T, E> { Ok(T), Err(E) }` |
| `interface` | interface (checked structurally) | `interface Drawable { met draw(); }` |
| `this` | the current object in a method | `this.count = start;` |
| `pub` | explicitly marks a declaration public (everything is public by default) | `pub fun api() { }` |
| `const` | constant: assigned once, never changed | `const N = 100;` |
| `if` / `elif` / `else` | conditional; `if` is also an expression | `x = if a > b { a } else { b };` |
| `while` | loop with a condition | `while (n > 0) { n -= 1; }` |
| `for` / `in` | loop over a collection, range or generator | `for i in 0 to 9 { }` |
| `do` | block expression: the value of the block's last expression | `y = do { a = 2; a * a };` |
| `break` / `continue` | leave the loop / next iteration, also with a label | `outer: for ... { break outer; }` |
| `return` | returns the function's result | `return x + 1;` |
| `pass` | empty statement | `if ready { pass; }` |
| `match` / `case` | pattern matching (values, tuples, enum variants, `if` guards) | `match r { case Result.Ok(v) => print(v), case _ => print("?") }` |
| `try` / `except` / `finally` | exception handling (`except*` for groups, `else`) | `try { ... } except ValueError as e { ... }` |
| `catch` | reserved (use `except`) | — |
| `raise` | raises an exception (`raise X from Y`) | `raise ValueError("bad argument");` |
| `with` | context manager (`__enter__` / `__exit__`) | `with open("a.txt") as f { ... }` |
| `defer` | runs a statement when the block exits (as in Go) | `defer f.close();` |
| `import` / `from` / `as` | import a module, selected names, alias; `import c "x.h"`, `import py "numpy"` | `from math import sqrt;` |
| `global` / `nonlocal` | assign to a module variable / an enclosing function's variable | `global counter;` |
| `lambda` | anonymous function (the keyword is optional: `x => x * 2`) | `lambda x => x + 1` |
| `yield` | lazily returns the next element from a generator | `yield i * i;` |
| `async` / `await` | asynchronous function / wait for a task's result | `result = await fetch(url);` |
| `spawn` | runs a call as a lightweight task (`Task`) | `t = spawn compute(10);` |
| `parallel` | parallel loop or query (thread pool) | `parallel for i in 0 to n reduce(+: s) { s += i; }` |
| `extern` | declares a function from a C library (FFI) | `extern "C" from "c" { fun(f64) cos(x: f64); }` |
| `unsafe` | block / function with raw memory operations (FFI) | `unsafe { ffi.write(p, b"Ax\x00"); }` |
| `and` / `or` / `not` | logical operators | `if a and not b { }` |
| `xor` | exclusive or (bitwise) | `a xor b` |
| `is` | identity / type test (`is not`) | `if x is none { }` |
| `in` | membership test (`not in`), also in `for` | `if 3 in items { }` |
| `true` / `false` / `none` | booleans and the absence of a value (aliases `True`, `False`, `None`) | `ok = true;` |

### Contextual (keywords only in their own place)

| Keyword | Where | What it does |
|---|---|---|
| `to`, `step` | ranges | `1 to 10`: inclusive range, `step`: increment (`0 to 1 step 0.25`) |
| `private`, `protected`, `public` | class members | access modifiers |
| `static`, `readonly` | class fields | field shared by the class / set only in the constructor |
| `prop`, `get`, `set`, `init` | properties | `prop age: int { get; private set; }` |
| `type` | declaration | type alias: `type Number = int \| float;` |
| `where` | generics, queries | type constraints (`where T: Comparable`) / filter in a query |
| `from`, `where`, `let`, `orderby`, `asc`, `desc`, `join`, `on`, `equals`, `group`, `by`, `into`, `select`, `skip`, `take`, `distinct` | LINQ queries | `from p in people where p.age > 18 orderby p.surname select p.name` |
| `reduce` | `parallel for` | combines thread results: `reduce(+: total)`, `reduce(max: m)` |
| `test` | module level | test block: `test "addition" { assert(1 + 1 == 2); }` |
| `del` | statement | deletes an element / field: `del items[0];` |
| `mat` | expression | matrix literal: `mat[1, 2; 3, 4]` |
| `end` | matrix index | last index: `A[end, 0]` |
| `fn` | type | function type: `fn(int) -> int` |
| `c`, `py` | `import` | `import c "header.h" as lib`, `import py "numpy" as np` |
| `_` | patterns, lambdas | wildcard pattern in `match`, lambda shorthand in queries (`select(_.age)`) |

### Built-in decorators

| Decorator | What it does |
|---|---|
| `@jit` | compiles the function to native code on first call (separately for each combination of argument types); options `strict`, `check`, `fast`, `backend = "llvm" / "c++"` |
| `@aot` | compiles immediately, at definition (requires type annotations) |
| `@parallel` | element-wise function: called with a matrix, it computes each element in parallel |
| `@inline` | hint to inline the function in native code |
| `@cuda` | GPU kernel launched with `cuda.launch(k, grid = ..., block = ...)(args)` |

## User guide

### 1. Installation

1. Install Visual Studio 2022+ with the "Desktop development with C++" workload (Linux/macOS: CMake and a C++20 compiler).
2. Build the interpreter: `build.bat` (Linux/macOS: `cmake -B build && cmake --build build`). Output: `bin\axiom.exe`.
3. (Optional) VS Code extension: `powershell -ExecutionPolicy Bypass -File tools\install-vscode.ps1`.
4. (Optional) add the `bin` directory to `PATH` to run plain `axiom`.

### 2. First program

Create `hello.ax`:

```axiom
fun main() {
    name = input("What is your name? ");
    print(f"Hello, {name}!");
    total = 0;
    for i in 1 to 10 { total += i; }
    print("Sum 1..10 =", total);
}
```

Run it: `axiom hello.ax`. The `main` function is called automatically (if it exists);
top-level statements run from the top. Every statement ends with `;`, blocks are `{ }`.

> Compiler messages are in Polish by default. Use `axiom --lang=en file.ax` or set
> `AXIOM_LANG=en` for English.

### 3. Interactive console

`axiom` with no arguments opens a REPL with history (arrow keys), completion (Tab) and timing
(`%time expression`). An expression without a semicolon prints its value.

### 4. Projects and packages

```powershell
axiom new app                  # directory with axiom.toml, src/main.ax, tests/
cd app
axiom run                      # runs src/main.ax
axiom test                     # test "..." { } blocks from the tests directory
axiom add tools --path ../tools                  # local dependency
axiom add json5 --git https://github.com/x/json5-ax --tag v1.0
axiom add vectors@^1.2         # dependency from the package registry
axiom publish                  # publish the project to the registry (AXIOM_REGISTRY or ~/.axiom/rejestr)
axiom search vector            # search the registry
axiom build src/main.ax -o app.exe   # standalone executable
```

### 5. Fast code: JIT, threads, GPU

- `jit_status(f)` / `jit_info(f)` tell whether a function runs natively and, if not, why (for example
  an unsupported construct: the interpreter then runs it with the same result).
- Choose the backend with `AXIOM_BACKEND=llvm|c++|auto`; `AXIOM_LLVM` points to LLVM (the `LLVM-C.dll`
  file or its directory), and the C++ compiler is detected automatically. `jit_backends()` shows what is available.
- `AXIOM_THREADS` sets the number of threads.
- GPU: `@cuda` kernels and tensors, see `examples/gpu.ax`. Requires an NVIDIA driver and the CUDA
  Toolkit (NVRTC); without them (or with `AXIOM_GPU=emulate`) the GPU is emulated on the CPU.

### 6. Python and C

```axiom
import py "statistics" as st;            # Python modules (AXIOM_PYTHON points to the installation)
print(st.mean([1, 2, 3, 4]));
import c "math.h" as cm;                 # functions from C headers
```

### 7. Tools

| Command | Purpose |
|---|---|
| `axiom file.ax [arg...]` | run a script (also `axiom run file.ax`) |
| `axiom check file.ax` | check syntax without running |
| `axiom test [file\|dir]` | run `test "..." { }` blocks (`--filter text`, `--junit report.xml`) |
| `axiom fmt [--check] file.ax` | format code (`--check` for CI) |
| `axiom lint file.ax` | warnings about suspicious code |
| `axiom doc file.ax -o doc.md` | documentation from `##` comments |
| `axiom prof file.ax` | profiler: time and call count per function |
| `axiom migrate script.py` | convert from Python (also `.m` from MATLAB / Octave), with a report of places to fix |
| `axiom --lang=en file.ax` | messages in English (or `AXIOM_LANG=en`) |

Interactive scripts (such as `examples\zgadywanka.ax`, which uses `input`) need a terminal,
because they read from the keyboard.

### 8. Common errors

| Message | Cause |
|---|---|
| `missing ';' at the end of the statement` | every statement ends with a semicolon (except the last one before `}`) |
| `'def' does not exist in Axiom` | functions are defined with `fun`, methods with `met` |
| `... must be an integer, not 'float'` | `/` always returns a float; use `//` for integer division |
| `jit_status: interpreter: ...` | a `@jit` function uses a construct outside the compiled subset: it works, but slower |

## VS Code

```powershell
powershell -ExecutionPolicy Bypass -File tools\install-vscode.ps1
```

The script installs the `tools/vscode-axiom` extension. After restarting VS Code and opening the
project folder (**File → Open Folder…**) you get:

- syntax highlighting and snippets (`fun`, `class`, `prop`, `test`, `from`...),
- a **language server** (`axiom lsp`): live syntax errors, completion (Ctrl+Space, after a dot),
  `##` documentation on hover, go to definition (F12), find references (Shift+F12),
  rename (F2), outline, formatting (Shift+Alt+F),
- a **debugger** (`axiom dap`): F5 on a `.ax` file, breakpoints (also conditional), stepping
  (F10/F11/Shift+F11), call stack, variables with expandable lists and objects, debug console,
- commands (Ctrl+Shift+P) to run the current file, run tests and open the REPL,
- tasks in `.vscode/tasks.json`: **Ctrl+Shift+B** runs the current file (syntax errors go to the
  *Problems* panel).

The extension looks for `bin\axiom.exe` in the open folder. Outside this project, set
`axiom.path` to the full path of `axiom.exe`.

## Tests

```powershell
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1           # interpreter tests
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1 -Update   # overwrite expected .out files
bin\axiom.exe test lib                                                 # tests written in Axiom
```

On GitHub, `.github/workflows/ci.yml` runs the tests on Windows, Linux and macOS.

## Documentation

The detailed documents are currently in Polish:

- [docs/spec.md](docs/spec.md): language specification (with planned features marked)
- [docs/grammar.ebnf](docs/grammar.ebnf): grammar
- [docs/implementacja.md](docs/implementacja.md): what works (stages 1–6) and current limitations

## Examples

| File | What it shows |
|---|---|
| `examples/hello.ax` | first script |
| `examples/linq.ax` | LINQ queries: query syntax, method syntax, parallel variant |
| `examples/klasy.ax` | `struct`, `enum` with data, `match`, exceptions, `con`/`met`/`fun`, inheritance |
| `examples/skladowe.ax` | access modifiers, properties, `static`, `readonly`, overloading, tests |
| `examples/zgadywanka.ax` | interactive guessing game (`input`, `random`, `main`) |
| `examples/generyki.ax` | `List<T>`, `Dict<K, V>`, generic classes and functions, inference, constraints |
| `examples/obliczenia.ax` | complex numbers, floating-point ranges, bytes |
| `examples/macierze.ax` | matrices, linear systems, regression, SVG plot |
| `examples/gpu.ax` | tensors, `@cuda` kernels, shared memory, queries on the GPU (emulated without a GPU) |
| `examples/python.ax` | Python bridge: `import py "statistics" as st`, Python objects and code |
| `examples/pokaz.ax` | tour of the whole specification |

## Status

| Stage | State |
|---|---|
| 1. Axiom Core | interpreter, standard library, tools (tests, formatter, docs, Python converter, LSP, debugger) |
| 2. Native Compiler | `@jit` / `@aot` → LLVM IR (ORC LLJIT or `clang`) or C++, FFI (`import c "…"`, `extern "C"`) |
| 3. JIT | type specialisation, `.axcache` cache, fusion of LINQ queries into a single loop |
| 4. Parallel Runtime | work-stealing thread pool, `parallel for … reduce`, `.par()`, task scheduler |
| 5. GPU Runtime | tensors, `@cuda` → NVRTC → CUDA Driver API, `cuda.launch` as a `Task`, GPU queries, CPU emulation |
| 6. Ecosystem | package registry (`axiom publish / search / add`), Python bridge (`import py`), profiler (`axiom prof`) |

Details and limitations: [docs/implementacja.md](docs/implementacja.md).

## Contributing

Contributions are welcome: bug reports, examples, standard library modules, documentation and
translations. See [CONTRIBUTING.md](CONTRIBUTING.md) to get started.

## License

Axiom is released under the [MIT License](LICENSE).
