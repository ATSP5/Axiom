# Axiom — stan implementacji (wersja 0.3)

Interpreter w C++20 (`bin/axiom.exe`): maszyna rejestrowa dla większości funkcji i interpreter drzewa składni
dla pozostałych, z narzędziami (testy, formatter, dokumentacja,
konwerter z Pythona i MATLAB-a, linter, profiler, menedżer pakietów, serwer języka, debugger). Typowane
funkcje `@jit` / `@aot` / `@parallel` są kompilowane do kodu natywnego przez systemowy kompilator C++.
JIT całych programów (LLVM) jest planowany.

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
| `src/vm.*` | Maszyna rejestrowa: tłumaczy proste funkcje i metody na instrukcje przy pierwszym wywołaniu. Domknięcia przechwytujące zmienne, `try`, `with`, `match`, `defer`, `async` i generatory wykonuje interpreter drzewa. `AXIOM_VM=0` wyłącza maszynę (wyniki muszą być te same) |
| `src/alloc.cpp` | Alokator małych bloków zastępujący `new` / `delete`; wyłącza go `-DAXIOM_SYSTEM_MALLOC` (np. dla AddressSanitizer) |
| `src/fast.h` | Szybkie ścieżki interpretera: odczyt bez kopiowania, arytmetyka, proste wywołania, bloki bez własnego zasięgu |
| `src/check.*` | Kontrola przed uruchomieniem: własność, zależności (`needs`), nagłówki kerneli `@cuda`; `axiom check --fix`, `axiom needs` |
| `src/proptest.cpp` | Testy własności: losowanie danych według typu i upraszczanie przykładu |
| `src/interp.*` | Zasięgi blokowe, instrukcje, klasy (MRO C3), przeciążanie, modyfikatory dostępu, właściwości, `static`, `readonly`, wyjątki (`except*`), moduły, `axiom test` |
| `src/generics.cpp` | Generyki: specjalizacje, ograniczenia (`A + B`, `where`), wnioskowanie (także z konstruktora), niejawne `this` |
| `src/eval.cpp` | Wyrażenia, zakresy (także zmiennoprzecinkowe), wyrażenia składane |
| `src/complex.cpp`, `src/bytes.cpp` | Typy `complex` i `bytes` (kodowania utf-8/16, ascii, latin-1, cp1250, cp1252) |
| `src/matrix.cpp` | Typ `Matrix`: literał `mat[...]`, indeksy i maski, operatory, redukcje, LU / QR / Jacobi, polyfit, interp1 |
| `src/numeric.cpp`, `src/numeric2.cpp` | Rozkłady, wartości własne, FFT, równania różniczkowe, optymalizacja, całkowanie, statystyka |
| `src/plot.cpp` | Moduł `wykres` (`pyplot`): wykresy SVG / HTML |
| `src/jit.cpp` | `@jit` / `@aot` / `@inline` / `@parallel`: tłumaczenie na C++ i kompilacja do `.axcache/` |
| `src/cuda.*` | Kernele `@cuda`: sterownik NVIDIA i NVRTC (ładowane przy pierwszym użyciu), `buffer<T>`, `cuda.launch`, strumienie, wiele kart, błędy z karty; tłumaczenie na CUDA C++ robi `src/jit.cpp` |
| `src/tensor.cpp` | Typ `tensor`: widoki, działania, redukcje i mnożenie na CPU (wiele rdzeni) i na karcie (generowane kernele) |
| `src/gen.cpp` | Generatory wykonywane bez osobnego włókna |
| `src/sched.cpp`, `src/coro.*` | Planista zadań na włóknach, kanały, blokady |
| `src/ffi.cpp` | Wywołania bibliotek C |
| `src/bigint.cpp` | `int` dowolnej precyzji |
| `src/net.cpp`, `src/sqlite.cpp`, `src/compress.cpp` | Gniazda i HTTP, SQLite, zlib / gzip / zip |
| `src/pkg.cpp`, `src/bundle.cpp`, `src/axc.cpp` | Menedżer pakietów, `axiom build`, moduły `.axc` |
| `src/lint.cpp`, `src/coverage.cpp`, `src/reflect.cpp` | Linter, pokrycie kodu testami, refleksja |
| `src/mconv.cpp`, `src/compat.cpp` | Konwerter MATLAB / Octave, zgodność z Pythonem i MATLAB-em |
| `src/stdlib.cpp` | Moduły `json`, `re`, `datetime`, `os`, `os.path`, `shutil`, `glob`, `subprocess`, `base64`, `hashlib`, `uuid`, `statistics`, `csv`, `itertools`, `functools` |
| `src/query.cpp` | LINQ: `from … select`, `.where().select()…`, tryb `parallel`/`.par()` |
| `src/builtins.cpp` | Funkcje i typy wbudowane, metody `str`/`list`/`dict`/`set`/`file`, moduły `math`, `time`, `random`, `sys`, `os` |
| `src/i18n.cpp` | Tłumaczenie komunikatów na angielski, domyślny język (polski: `AXIOM_LANG=pl`, `--lang=pl`) |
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
- `int` dowolnej precyzji, leniwe generatory (także nieskończone), dziedziczenie po typach wbudowanych.
- Zadania `spawn` / `async` / `await` na planiście, `Channel`, `Mutex`, `RwLock`, `Semaphore`, `Atomic`, `gather`.
- FFI do C: `extern "C" from "..."`, `import c "..."`, moduł `ffi`.
- Kompilacja funkcji `@jit` / `@aot` / `@parallel` (rozdział 12 specyfikacji); `jit_status(f)` podaje wynik.
- **Kernele `@cuda`** na kartach NVIDIA (rozdział 15 specyfikacji): `buffer<T>`, `cuda.launch`, atomiki, pamięć
  współdzielona, strumienie, wiele kart, wyjątki z karty.
- **Tensory** n-wymiarowe na CPU i na karcie (rozdział 16), także jako parametry `@jit` i `@cuda`.
- Narzędzia: `axiom test` (JUnit, pokrycie kodu), `fmt`, `lint`, `prof`, `doc`, `migrate`, `build`, `lsp`, `dap`,
  pakiety (`new`, `add`, `install`, `update`), komunikaty EN.
- **Kontrola przed uruchomieniem** (spec 8.2–8.3): tryby parametrów `mut` / `move`, wyrażenie `move x`, klauzula
  `needs net, db, fs, proc, env, ffi`; te same błędy pokazuje LSP. `axiom migrate` sam dopisuje `mut` i `needs`.
- **Testy własności** (spec 22.1): `test "..." (x: int, xs: List<int>) where ... { }`, `--trials`, `--seed`.
- Macierze (`mat[1, 2; 3, 4]`, spec 23), wykresy (`import wykres`), biblioteka standardowa (spec 24).

## Ograniczenia

| Obszar | Zachowanie dziś | Docelowo |
|---|---|---|
| Wykonanie | Maszyna rejestrowa i interpreter AST: w 10 programach z `bench/` średnio ok. 0,6 czasu CPythona 3.14 (od 0,15 w pętli zmiennoprzecinkowej do 1,0 dla tekstów i wywołań). Wolniejsze niż w CPythonie: generatory (ok. 1,2), tworzenie obiektów i małe funkcje (1,1–1,5), wyjątki (1,5), właściwości z kodem (1,9), argumenty domyślne i nazwane (2–2,3) | Maszyna dla wszystkich funkcji, JIT całych programów (LLVM ORC) |
| `@jit`, `@aot`, `@parallel` | Tylko typowany podzbiór (`bool`, `int`, `float`, `Matrix`, `List<f64>`, `List<int>`); wymagany kompilator C++. Szybkość jak w C++ (`bench/native.ps1`), ale listy są kopiowane przy każdym wywołaniu. `@jit` poza podzbiorem wraca do interpretera, `@aot` i `@jit(strict = true)` zgłaszają błąd | Pełny język, bez zewnętrznego kompilatora |
| `@layout`, `@export` | Akceptowane, bez wpływu na wykonanie | Układ pamięci i biblioteki dla C |
| `parallel for`, `parallel from`, `.par()` | W interpreterze wykonywane sekwencyjnie; `parallel for` w funkcjach `@jit` używa wielu rdzeni | Wiele rdzeni także w kodzie interpretowanym |
| `spawn`, `async`/`await` | Zadania przełączane kooperacyjnie na jednym wątku systemowym | Wiele wątków |
| Błędy typów i dostępu | Zgłaszane w czasie wykonania (`TypeError`, `AttributeError`) | W czasie kompilacji |
| Generyki | Specjalizacja i kontrola typów w czasie wykonania | Monomorfizacja |
| FFI | Tylko C ABI | C++, C#, most do Pythona |
| `tensor` | Kształty sprawdzane w czasie wykonania; bez DLPack; maska jako indeks działa tylko na CPU; funkcje `@parallel` liczą tylko na CPU | Sprawdzanie kształtów przed uruchomieniem, DLPack |
| `@cuda` | Tylko karty NVIDIA, typowany podzbiór jak w `@jit` z `buffer<T>` i `tensor<T, ?>` zamiast list i macierzy; potrzebny CUDA Toolkit (NVRTC). Sprawdzone na jednej karcie (RTX 5070, Windows); obsługa wielu kart sprawdzona tylko na kartach wirtualnych (`AXIOM_CUDA_VIRTUAL`). CI nie ma GPU i sprawdza tylko tłumaczenie | `struct` i `vec<T, N>` w kernelach, inne akceleratory |
| `axiom build` z `@cuda` | Program zawiera źródło, a nie skompilowany kernel: bez `.axcache` potrzebuje NVRTC | Kernele w programie |
| Własność | Śledzi aliasy w polach, kolekcjach i wynikach funkcji Axiom; nie widzi zmian przez obiekty nieznanego pochodzenia, a niepewnych przypadków nie zgłasza | Pełna kontrola statyczna |
| `needs` | Metody obiektów o nieznanym typie sprawdzane dopiero w czasie działania (`NeedsError`); konsola, czas i liczby losowe nie są śledzone | Pełna kontrola statyczna |
| Macierze | 2D (f64 i zespolone), własne algorytmy bez BLAS/LAPACK; `eig` tylko dla symetrycznych (`eigvals` dla dowolnych) | BLAS/LAPACK |
| Wykresy | 2D do SVG/HTML | 3D, okno interaktywne, PNG/PDF |
| `import py "…"`, `bytearray`, właściwości statyczne | Niedostępne | Planowane |
| Pamięć | Zliczanie referencji (cykle referencji nie są zwalniane) | RC + wykrywanie cykli |
| Debugger | Jeden wątek | Wiele wątków |
| LSP | Analiza tekstowa deklaracji (bez typów), zmiana nazwy w otwartych plikach | Pełna analiza semantyczna |

## Testy

`tests/run_tests.ps1` uruchamia:

- każdy `tests/test_*.ax` i porównuje stdout+stderr oraz kod wyjścia z `tests/test_*.out`,
- każdy `tests/repl_*.in` jako wejście konsoli interaktywnej,
- każdy `tests/cmd_*.args` jako argumenty `axiom` (po jednym w linii; np. `test`, `fmt`, `doc`, `migrate`).

Flaga `-Update` przepisuje oczekiwane wyniki, `-Filter tekst` wybiera testy. Testy w samym języku
(`test "..." { }`) uruchamia `axiom test` (np. `axiom test lib`).
