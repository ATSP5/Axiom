# Axiom — stan implementacji (etap 1: Axiom Core, wersja 0.2)

Interpreter drzewa składni w C++20 (`bin/axiom.exe`) z narzędziami (testy, formatter, dokumentacja,
konwerter z Pythona, serwer języka, debugger). Ten etap realizuje rozdziały 1–14 i 22 specyfikacji na
poziomie semantyki. Wydajność kodu natywnego (JIT/AOT, SIMD, GPU) przyjdzie w etapach 2–5.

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
| `src/query.cpp` | LINQ: `from … select`, `.where().select()…`, tryb `parallel`/`.par()` |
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

## Ograniczenia etapu 1 (świadome uproszczenia)

| Obszar | Zachowanie w etapie 1 | Docelowo |
|---|---|---|
| Wykonanie | Interpreter AST (kilka razy wolniejszy od CPythona) | Bytecode + JIT LLVM ORC (etap 3) |
| `@jit`, `@aot`, `@parallel`, `@inline`, `@layout`, `@export` | Akceptowane, bez wpływu na wykonanie | Etapy 2–3 |
| `parallel for`, `parallel from`, `.par()` | Wykonywane sekwencyjnie, z zachowaniem semantyki kolejności | Etap 4 |
| `spawn`, `async`/`await`, `gather` | Wykonywane od razu, wynik w obiekcie `Task` | Scheduler zadań (etap 4) |
| `Mutex`, `Channel`, `Atomic` | Niedostępne | Etap 4 |
| `yield` | Generator jest wykonywany zachłannie do listy (bez nieskończonych generatorów) | Etap 2 |
| Błędy typów i dostępu | Zgłaszane w czasie wykonania (`TypeError`, `AttributeError`) | W czasie kompilacji |
| Generyki | Specjalizacja i kontrola typów w czasie wykonania | Monomorfizacja (etap 2) |
| `int` | 64-bitowy z wykrywaniem przepełnienia (`OverflowError`) | Dowolna precyzja |
| `extern "C"`, `import c "…"` | Składnia przyjmowana, wywołanie zgłasza `NotImplementedError` | Etap 2 (FFI) |
| `@cuda`, `gpu`, `cuda`, `tensor` | Składnia przyjmowana, użycie zgłasza `NotImplementedError` | Etap 5 |
| Macierze | 2D, tylko f64, własne algorytmy (LU, QR, Jacobi), bez wielowątkowości | Tensory, typy elementów, BLAS/LAPACK, GPU (sekcja 6 planu) |
| Wykresy | SVG/HTML 2D (`plot`, `scatter`, `bar`, `hist`, `subplot`) | 3D, okno interaktywne, PNG/PDF |
| `import py "…"`, `bytearray`, właściwości statyczne | Niedostępne | Etapy 4–6 |
| Dziedziczenie po typach wbudowanych (`class X(list)`) | Niedostępne | Etap 2 |
| Pamięć | `shared_ptr` (cykle referencji nie są zwalniane) | RC + wykrywanie cykli |
| Debugger | Jeden wątek, bez zatrzymań na wyjątkach, `input()` niedostępne w trakcie debugowania | Etap 4 |
| LSP | Analiza tekstowa deklaracji (bez typów), zmiana nazwy w otwartych plikach | Pełna analiza semantyczna |

## Testy

`tests/run_tests.ps1` uruchamia:

- każdy `tests/test_*.ax` i porównuje stdout+stderr oraz kod wyjścia z `tests/test_*.out`,
- każdy `tests/repl_*.in` jako wejście konsoli interaktywnej,
- każdy `tests/cmd_*.args` jako argumenty `axiom` (po jednym w linii; np. `test`, `fmt`, `doc`, `migrate`).

Flaga `-Update` przepisuje oczekiwane wyniki, `-Filter tekst` wybiera testy. Testy w samym języku
(`test "..." { }`) uruchamia `axiom test` (np. `axiom test lib`).
