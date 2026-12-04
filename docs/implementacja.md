# Axiom — stan implementacji (etapy 1–6)

Interpreter drzewa składni w C++20 (`bin/axiom.exe`) z narzędziami (testy, formatter, dokumentacja,
konwerter z Pythona, serwer języka, debugger), kompilatorem kodu natywnego dla funkcji `@jit` / `@aot`
(LLVM IR albo C++), pulą wątków, środowiskiem GPU (CUDA albo emulacja) oraz ekosystemem (pakiety
z rejestru, most do Pythona, profiler). Opis etapów 2–6: sekcja [Kod natywny, równoległość, GPU,
ekosystem](#kod-natywny-równoległość-gpu-ekosystem-etapy-26).

## Budowanie i uruchamianie

```bat
build.bat                      :: MSVC (Visual Studio z "Desktop development with C++")
bin\axiom.exe examples\hello.ax
bin\axiom.exe                  :: REPL (historia, strzałki, Tab, %time)
bin\axiom.exe check plik.ax    :: tylko analiza składni
bin\axiom.exe test tests\narzedzia  :: bloki test "..." { }
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1
```

Poza Windows: `cmake -B build && cmake --build build` (plik wykonywalny trafia do `bin/`).
Ciągła integracja: `.github/workflows/ci.yml` (Windows, Linux, macOS).

## Struktura kodu

| Plik | Zawartość |
|---|---|
| `src/lexer.*` | Tokeny (nowa linia = biały znak), f-stringi i `$"..."`, `b"..."`, sufiksy liczb (`i32`, `f32`, `4i`) |
| `src/parser.*`, `src/ast.h` | Parser rekurencyjny: bloki `{ }`, wymagany `;`, `fun`/`met`/`con`, modyfikatory składowych, `prop`, `where`, lambdy `x => ...`, bloki `test`, LINQ, wzorce `match` |
| `src/value.h`, `src/objects.cpp` | Wartości, słowniki z zachowaniem kolejności, równość, haszowanie, `str`/`repr`, formatowanie |
| `src/interp.*` | Zasięgi blokowe, instrukcje, klasy (MRO C3), przeciążanie, modyfikatory dostępu, właściwości, `static`, `readonly`, wyjątki (`except*`), moduły, `axiom test` |
| `src/generics.cpp` | Generyki: specjalizacje, ograniczenia (`A + B`, `where`), wnioskowanie (także z konstruktora), niejawne `this` |
| `src/eval.cpp` | Wyrażenia, zakresy (także zmiennoprzecinkowe), wyrażenia składane |
| `src/complex.cpp`, `src/bytes.cpp` | Typy `complex` i `bytes` (kodowania utf-8/16, ascii, latin-1, cp1250) |
| `src/matrix.cpp` | Typ `Matrix`: literał `mat[...]`, indeksy i maski, operatory, redukcje, LU / QR / Jacobi, polyfit, interp1 |
| `src/plot.cpp` | Moduł `wykres` (`pyplot`): wykresy SVG / HTML |
| `src/stdlib.cpp` | Moduły `json`, `re`, `datetime`, `os`, `os.path`, `shutil`, `glob`, `subprocess`, `base64`, `hashlib`, `uuid`, `statistics`, `csv`, `itertools`, `functools` |
| `src/query.cpp` | LINQ: `from … select`, `.where().select()…`, tryb `parallel`/`.par()`, `device = gpu` |
| `src/jit.cpp` | `@jit` / `@aot` / `@parallel`: wnioskowanie typów, generowanie C++, fuzja zapytań, wybór backendu, `jit_info` / `jit_ir` / `jit_backends` |
| `src/jit_llvm.inl` | Backend LLVM: tekstowe LLVM IR, ORC LLJIT przez dynamicznie ładowane LLVM-C albo `clang` |
| `src/pool.*` | Parallel Runtime: stała pula wątków z podkradaniem pracy (`AXIOM_THREADS`) |
| `src/sched.cpp`, `src/coro.cpp` | Planista zadań na włóknach: `spawn`, `async`/`await`, `Channel`, `Mutex`, `Atomic` |
| `src/gpu.cpp` | GPU Runtime: tensory, `@cuda` → CUDA C → NVRTC → CUDA Driver API, emulacja na CPU |
| `src/pybridge.cpp` | Most do Pythona: `import py "…"`, moduł `python` |
| `src/pkg.cpp` | Menedżer pakietów: `axiom.toml`, `axiom.lock`, zależności path / git / rejestr, `publish`, `search` |
| `src/builtins.cpp` | Funkcje i typy wbudowane, metody `str`/`list`/`dict`/`set`/`file`, moduły `math`, `time`, `random`, `sys`, `os` |
| `src/i18n.cpp` | Komunikaty po angielsku (`AXIOM_LANG=en`, `--lang=en`) |
| `src/tools.*` | `axiom fmt` (axfmt), `axiom doc` (axdoc), `axiom migrate` (Python → Axiom) |
| `src/lsp.cpp`, `src/json.h` | Serwer języka (`axiom lsp`) |
| `src/dap.cpp` | Debugger (`axiom dap`, Debug Adapter Protocol) |
| `src/main.cpp` | CLI, REPL z edycją linii, UTF-8 w konsoli Windows |
| `lib/` | Biblioteka standardowa w Axiom (`kolekcje`: `Kolejka`, `Stos`, `Licznik`, z testami) |
| `tools/vscode-axiom/` | Rozszerzenie VS Code (klient LSP bez zależności npm, debugger, fragmenty kodu) |
| `tools/install-vscode.ps1` | Instalacja rozszerzenia |

## Co działa

- Bloki `{ }`, dowolne wcięcia i łamanie linii, instrukcje zakończone `;` (można pominąć tylko przed `}`
  oraz po ostatniej instrukcji w REPL).
- `fun` / `met` / `con`, typ zwracany `fun(T) f()` sprawdzany przy `return`, niejawne `this` (także
  w lambdach i funkcjach zagnieżdżonych w metodach — również przy przypisaniu do pola), `fun` w klasie
  jako funkcja statyczna, `super().con(...)`. Ostrzeżenie przy przypisaniu do nazwy podobnej do pola.
- **Przeciążanie** funkcji i metod z wyborem najlepiej pasującego wariantu (8.1).
- **Modyfikatory** `private` / `protected` / `public`, **właściwości** `prop` (pełne, wyrażeniowe,
  automatyczne z `private set`), pola `static`, pola `readonly`.
- Generyki jak w C#: `List<T>`, `Dict<K, V>`, `Set<T>` z kontrolą typu elementów, klasy/struktury/
  interfejsy/enumy generyczne (warianty i `fun` statyczne znają `T`), metody i funkcje generyczne
  z wnioskowaniem, wnioskowanie z konstruktora (`Box(5)` → `Box<int>`), ograniczenia `T: A + B`
  i `where`, niezmienniczość, nazwy `f64` w specjalizacjach, `type(List<int>())` → `List<int>`.
- Zasięg blokowy, `global`/`nonlocal`, świeże wiązanie zmiennej pętli w każdej iteracji.
- Typy w adnotacjach sprawdzane w czasie wykonania: `i8`…`u64`, konwersja `int → f32/f64`, `complex`,
  `bytes`, `T?`, unie `A | B`, klasy, interfejsy (strukturalnie), aliasy `type`.
- Liczby zespolone (`3 + 4i`, `math.sqrt(-1) == 1i`), zakresy `0 to 1 step 0.25`, `bytes` i kodowania.
- Funkcje: argumenty domyślne (obliczane przy każdym wywołaniu), nazwane, `*args`, `**kwargs`, `/`, `*`,
  lambdy `=>` (także `x => ...` bez słowa `lambda`) i blokowe, domknięcia, dekoratory, rekurencja (limit 3000).
- `class`, `struct`, `enum` (proste i z danymi), `interface`, `match` z wzorcami, wyjątki
  (`try/except/except*/else/finally`, `raise … from`), `with`, `defer`, etykiety pętli, `:=`, `??`, `?.`.
- LINQ: wszystkie klauzule z rozdziału 14.2, ponad 50 operatorów metod, `_`, `parallel`/`.par()`.
- Moduły `.ax` (`import a.b`, `from x import y`, importy względne, pakiety z `module.ax`), `AXIOM_PATH`.
- Narzędzia: `axiom test` (z raportem JUnit), `fmt`, `doc`, `migrate`, `lsp`, `dap`, komunikaty EN.
- Macierze (`mat[1, 2; 3, 4]`, spec 23), wykresy (`import wykres`), biblioteka standardowa (spec 24).

## Kod natywny, równoległość, GPU, ekosystem (etapy 2–6)

### Native Compiler i JIT (etapy 2–3)

Funkcja z `@jit` (albo `@aot` — kompilacja przy definicji, `@parallel` — funkcja elementowa) jest przy
pierwszym wywołaniu tłumaczona dla typów argumentów (specjalizacja: osobny wariant dla każdej sygnatury).
Podzbiór: liczby (`int`, `float`, `bool`), `Matrix`, `List<f64>` / `List<int>`, pętle po zakresach,
`parallel for … reduce(...)`, funkcje matematyczne, wywołania innych funkcji z podzbioru, zmienne modułu,
wyjątki (`ZeroDivisionError`, `IndexError`, `OverflowError`, `AssertionError` …) z tymi samymi
komunikatami co w interpreterze. Poza podzbiorem funkcja działa w interpreterze (`jit_status(f)` podaje
powód; `@jit(strict = true)` zamienia to w błąd).

Backendy (`AXIOM_BACKEND=llvm|c++|auto`, `@jit(backend = "llvm")`):

| Backend | Jak | Wymaga |
|---|---|---|
| `llvm` (ORC) | LLVM IR → LLJIT w procesie (optymalizacja `default<O2>`) | biblioteka LLVM-C (LLVM 15+; `AXIOM_LLVM` = plik albo katalog) |
| `llvm` (clang) | LLVM IR → `clang -O2 -shared` → biblioteka w `.axcache` | `clang` na PATH albo `AXIOM_CLANG` |
| `c++` | C++ → `cl` / `c++` → biblioteka w `.axcache` | kompilator C++ |

LLVM IR nie odwołuje się do żadnych symboli zewnętrznych: funkcje matematyczne, alokacja macierzy,
zgłaszanie błędów i pula wątków są przekazywane w strukturze kontekstu. `jit_ir(f)` zwraca tekst IR
(bez potrzeby instalowania LLVM), `jit_info(f)` — backend i warianty, `jit_backends()` — co jest dostępne.

**Fuzja zapytań:** łańcuch `źródło.where(…).select(…).take(n)….sum()` (także `count`, `min`, `max`,
`average`, `any`, `all`, `first`) w funkcji `@jit` jest kompilowany do jednej pętli bez list pośrednich;
`.par()` dzieli ją na fragmenty wykonywane w puli wątków (backend C++).

### Parallel Runtime (etap 4)

Stała pula wątków (`src/pool.cpp`) z kolejką fragmentów na wątek i podkradaniem pracy. Używają jej
`parallel for` w kodzie natywnym (redukcje: osobny wynik na fragment, łączone deterministycznie
w kolejności fragmentów), funkcje elementowe `@parallel`, fuzja `.par()`, operacje na tensorach CPU
i mnożenie tensorów. Liczba wątków: `AXIOM_THREADS` (domyślnie liczba rdzeni); zagnieżdżone pętle
równoległe wykonują się sekwencyjnie w wątku, który je napotkał.

### GPU Runtime (etap 5)

```axiom
@cuda
fun saxpy(n: i32, a: f32, x: buffer<f32>, y: buffer<f32>) {
    i = gpu.global_id();
    if (i < n) { y[i] = a * x[i] + y[i]; }
}
x = tensor.ones<f32>(n).to(gpu); y = tensor.arange<f32>(n).to(gpu);
await cuda.launch(saxpy, grid = (n + 255) // 256, block = 256)(n, 2.0, x, y);
```

- **Tensory**: `tensor.zeros / ones / empty / full / rand / arange / linspace / from_list` z typem
  `<f32>`, `<f64>`, `<i32>`, `<i64>`, `<bool>` i `device = gpu`; `.to(gpu)`, `.to(cpu)`, `to_list`,
  `to_matrix`, `item`, `astype`, `reshape`, `T`, indeksy `t[i, j]`, operatory `+ - * /` (z liczbą albo
  tensorem tego samego kształtu), `@`, redukcje `sum / min / max / mean`. Na GPU operacje są kernelami
  generowanymi automatycznie (redukcja drzewiasta w pamięci współdzielonej).
- **Kernele `@cuda`**: parametry `buffer<T>` i skalary z adnotacjami, zmienne lokalne (typ wnioskowany),
  `if` / `while` / `for i in a to b` / `range`, funkcje matematyczne, `gpu.global_id(d)`, `local_id`,
  `block_id`, `block_dim`, `grid_dim`, `sync_threads()`, `gpu.shared<T, N>()`, `gpu.atomic_add / max /
  min`, wywołania zwykłych funkcji z adnotacjami typów (`fun(f32) f(x: f32)` → `__device__`).
  `kernel.source()` pokazuje wygenerowany CUDA C.
- **Uruchamianie**: `cuda.launch(k, grid = …, block = …)(argumenty)` zwraca `Task`; CPU działa dalej,
  `await` czeka na koniec pracy strumienia. `cuda.synchronize()`, `with cuda.stream() { … }`,
  `cuda.info()`, `cuda.available()`, `cuda.device_count()`.
- **Zapytania**: `tensor.par(device = gpu).sum()` (także `min`, `max`, `average`, `count`) liczy agregat
  na urządzeniu tensora; zapytania z etapami (`where`, `select`) wykonują się na CPU.
- **Biblioteki** (ładowane dynamicznie, bez zależności przy budowaniu): sterownik (`nvcuda.dll` /
  `libcuda.so`) i NVRTC z CUDA Toolkit (`CUDA_PATH`, `AXIOM_NVRTC`) — wybierana jest wersja, która
  obsługuje architekturę karty (np. CUDA 12.x dla Pascal, sm_61).
- **Emulacja**: bez GPU, z `AXIOM_GPU=emulate` albo po `cuda.emulate(true)` urządzenie `gpu` działa na CPU:
  kernel wykonuje interpreter wątek po wątku (z `sync_threads` — wątki bloku jako zadania planisty z barierą).
  Kernel musi mieścić się w tym samym podzbiorze co na GPU, więc program działa tak samo w obu trybach
  (`tests/test_gpu.ax` daje identyczny wynik).

### Ekosystem (etap 6)

- **Rejestr pakietów**: katalog `<rejestr>/<nazwa>/<wersja>/` (lokalny albo udział sieciowy; `--registry`,
  `[registry] path` w `axiom.toml`, `AXIOM_REGISTRY`, domyślnie `~/.axiom/rejestr`). `axiom publish
  [--dry-run]` kopiuje pakiet atomowo (opublikowane wersje są niezmienne; zależności `path` są
  odrzucane), `axiom search [tekst]`, `axiom add nazwa` / `nazwa@^1.2`, zależność `nazwa = "^1.2"` albo
  `{ version = "~1.2.3", registry = "…" }`. Zakresy semver: `^`, `~`, `=`, `>=`/`<` (przecinek = i), `*`;
  wybierana jest najwyższa pasująca wersja, `axiom.lock` ją zapamiętuje, dopóki spełnia zakres.
- **Most do Pythona**: `import py "statistics" as st` (biblioteka Pythona ładowana dynamicznie,
  stabilne C API; `AXIOM_PYTHON` = katalog instalacji albo plik biblioteki). Wartości proste, listy,
  krotki i słowniki są kopiowane, pozostałe obiekty opakowane (atrybuty, wywołania z argumentami
  nazwanymi, indeksy, iteracja, operatory); wyjątki Pythona → wyjątki Axiom. Moduł `python`:
  `eval`, `exec`, `import_module`, `available`, `version`, `info`. Atrybuty dynamiczne zapewnia
  ogólny mechanizm `__getattr__` (działa też w klasach użytkownika).
- **Profiler**: `axiom prof [--top N] [--sort total|self|calls] plik.ax`.
- **Biblioteki numeryczne**: `Matrix` (spec 23), tensory (wyżej), moduł `statistics`, `numeric`.

## Ograniczenia (świadome uproszczenia)

| Obszar | Obecne zachowanie | Docelowo |
|---|---|---|
| Wykonanie | Interpreter AST; kod natywny tylko dla funkcji `@jit` / `@aot` z podzbioru języka | Bytecode, JIT gorących funkcji bez adnotacji |
| Backend LLVM | Fuzja `.par()` wykonuje się sekwencyjnie (równolegle tylko w backendzie C++) | Równoległa fuzja w LLVM |
| Zapytania na GPU | Tylko agregaty bez etapów pośrednich; `where` / `select` liczone na CPU | Kompilacja lambd do kerneli |
| Kernele `@cuda` | Bufory płaskie (indeks jednowymiarowy), bez list, klas i wyjątków; jedno urządzenie, jeden strumień | Wiele urządzeń i strumieni, MLIR |
| Tensory | Operatory elementowe bez rozgłaszania kształtów (broadcasting) | Rozgłaszanie, cuBLAS |
| Most do Pythona | Jeden wątek; funkcji Axiom nie można przekazać do Pythona (callbacki) | Wywołania zwrotne |
| Rejestr pakietów | Katalog plików (bez serwera HTTP i podpisów) | Serwer rejestru |
| Błędy typów i dostępu | Zgłaszane w czasie wykonania (`TypeError`, `AttributeError`) | W czasie kompilacji |
| Generyki | Specjalizacja i kontrola typów w czasie wykonania | Monomorfizacja |
| Macierze | 2D, f64, własne algorytmy (LU, QR, Jacobi) | BLAS / LAPACK |
| Wykresy | SVG/HTML 2D (`plot`, `scatter`, `bar`, `hist`, `subplot`) | 3D, okno interaktywne, PNG/PDF |
| Pamięć | `shared_ptr` (cykle referencji nie są zwalniane) | RC + wykrywanie cykli |
| LSP | Analiza tekstowa deklaracji (bez typów), zmiana nazwy w otwartych plikach | Pełna analiza semantyczna |

## Testy

`tests/run_tests.ps1` uruchamia:

- każdy `tests/test_*.ax` i porównuje stdout+stderr oraz kod wyjścia z `tests/test_*.out`,
- każdy `tests/repl_*.in` jako wejście konsoli interaktywnej,
- każdy `tests/cmd_*.args` jako argumenty `axiom` (po jednym w linii; np. `test`, `fmt`, `doc`, `migrate`).

Flaga `-Update` przepisuje oczekiwane wyniki, `-Filter tekst` wybiera testy. Testy w samym języku
(`test "..." { }`) uruchamia `axiom test` (np. `axiom test lib`).
