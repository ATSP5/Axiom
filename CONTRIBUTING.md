# Contributing to Axiom

Thanks for your interest in Axiom! Bug reports, examples, standard library modules, documentation,
translations and compiler work are all welcome. Issues and pull requests may be written in English
or Polish.

## Ways to help

- **Report a bug:** open an issue with a minimal `.ax` script, the command you ran, the output you
  expected and the output you got, plus your OS.
- **Suggest a feature:** open an issue describing the use case first, before writing a large change.
- **Pick up an issue:** look for the `good first issue` and `help wanted` labels.
- **Good places to start:** new modules in `lib/`, new examples in `examples/`, English translations
  of compiler messages (`src/i18n.cpp`) and of the documents in `docs/`, the VS Code extension
  in `tools/vscode-axiom`.

## Building

The interpreter is a single C++20 executable with no required external dependencies.

**Windows** (Visual Studio 2022+ with "Desktop development with C++"):

```bat
build.bat            :: release build -> bin\axiom.exe
build.bat debug      :: debug build with symbols
```

**Linux / macOS** (CMake 3.16+ and a C++20 compiler):

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4          # -> bin/axiom
```

LLVM, a C++ compiler for the JIT, CUDA and Python are optional: they are loaded at run time when
available. See "Fast code" in the [README](README.md#5-fast-code-jit-threads-gpu) for the
environment variables.

## Running the tests

```powershell
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1           # interpreter tests
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1 -Filter linq   # only matching tests
bin\axiom.exe test lib                                                 # tests written in Axiom
```

On Linux / macOS run the same script with `pwsh ./tests/run_tests.ps1`.

`tests/run_tests.ps1` compares stdout, stderr and the exit code with the matching `.out` file:

| File | How it runs |
|---|---|
| `tests/test_*.ax` | `axiom file.ax` |
| `tests/repl_*.in` | the REPL, with the file as keyboard input |
| `tests/cmd_*.args` | `axiom` with the arguments listed in the file, one per line |

To add a test, create the input file, generate its expected output with `-Update`, then **read the
generated `.out` file** to make sure it is actually correct before committing it. The tests run
with Polish messages (`AXIOM_LANG=pl`).

CI (`.github/workflows/ci.yml`) builds and runs all tests on Windows, Linux and macOS for every
push and pull request.

## Project layout

| Path | Contents |
|---|---|
| `src/lexer.*`, `src/parser.*`, `src/ast.h` | tokenizer, parser and syntax tree |
| `src/interp.*`, `src/eval.cpp`, `src/objects.cpp`, `src/builtins.cpp`, `src/stdlib*.cpp` | tree-walking interpreter, built-ins and native standard library |
| `src/jit.cpp`, `src/jit_llvm.inl` | `@jit` / `@aot` / `@inline` / `@parallel` native compilation (LLVM and C++ backends) |
| `src/pool.cpp`, `src/sched.cpp`, `src/coro.cpp` | work-stealing thread pool, `spawn` / `async` / `await` task scheduler |
| `src/query.cpp` | LINQ queries |
| `src/matrix.cpp`, `src/numeric*.cpp`, `src/plot.cpp` | matrices, numerics, plots |
| `src/gpu.cpp` | tensors and `@cuda` kernels |
| `src/ffi.cpp`, `src/pybridge.cpp` | C FFI and the Python bridge |
| `src/tools.cpp`, `src/mconv.cpp` | formatter, doc generator, Python and MATLAB converters |
| `src/lsp.cpp`, `src/dap.cpp`, `src/lint.cpp` | language server, debugger, linter |
| `src/pkg.cpp`, `src/axc.cpp`, `src/bundle.cpp` | projects, package registry, compiled `.axc` modules, `axiom build` executables |
| `src/i18n.cpp` | Polish → English message translations |
| `lib/` | standard library modules written in Axiom |
| `docs/` | specification, grammar, implementation notes |
| `examples/` | example programs |
| `tools/vscode-axiom/` | VS Code extension |

## Pull requests

1. Fork the repository and create a branch from `main`.
2. Keep each pull request focused on one change.
3. Add or update tests for any behaviour you change.
4. Run the test suite locally and make sure it passes.
5. Format Axiom code with `axiom fmt` and follow the style of the surrounding C++ code.
6. If you change the language, update `docs/spec.md` (and `docs/grammar.ebnf` for syntax).
7. Describe what you changed and why in the pull request.

## License

By contributing, you agree that your contributions will be licensed under the
[MIT License](LICENSE).
