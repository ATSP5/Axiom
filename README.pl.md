# Axiom

[English](README.md) | **Polski**

Język skryptowy o ergonomii Pythona i składni w stylu C#, z generykami, LINQ, macierzami, współbieżnością
i FFI do C. **Bloki wyznaczają nawiasy klamrowe `{ }`**, a **instrukcje kończy średnik `;`**. Wcięcia
i nowe linie nie mają znaczenia. Typowane funkcje numeryczne z `@jit` są kompilowane do kodu natywnego.

> **Stan: wczesna wersja (0.3).** Programy wykonuje interpreter średnio szybszy od CPythona
> (ok. 0,6 jego czasu w `bench/`; wyniki: [README.md](README.md#performance)).
> Natywnie działają tylko funkcje `@jit` / `@aot` / `@parallel` z typowanego podzbioru (wymagają kompilatora
> C++ w systemie). Kernele `@cuda` działają na kartach NVIDIA. JIT całych
> programów przez LLVM jest planowany.

```axiom
fun(str) powitanie(imie: str) {
    return f"Cześć, {imie}!";
}

class Licznik {
    ile: i32 = 0;
    con(start: i32) { this.ile = start; }       # parametr przesłania pole -> this.
    met(i32) Count() { return ile + 1 }         # typ zwracany w nawiasie, pole bez this.
    met Reset() { ile = 0; }                    # bez typu zwracanego
}

class Box<T> {                                  # generyki jak w C#
    wartosc: T;
    con(v: T) { wartosc = v; }
    met(T) get() { return wartosc; }
}

liczby = List<int>();                           # List<T>, Dict<K, V>, Set<T> pilnują typu elementów
liczby.append(Box<int>(5).get());

dorosli = from o in osoby
          where o.wiek >= 18
          orderby o.nazwisko
          select o.imie;

for imie in dorosli { print(powitanie(imie)); }
```

| Składnia | Znaczenie |
|---|---|
| `fun nazwa(...) { }`, `fun(T) nazwa(...) { }` | funkcja (w klasie: statyczna) |
| `met nazwa(...) { }`, `met(T) nazwa(...) { }` | metoda, obiekt dostępny jako `this`; pola i metody także bez `this.` |
| `class Box<T>`, `fun f<T: Ograniczenie>(...)` | typy i funkcje generyczne, `Box<int>(5)`, `f<str>(...)` lub wnioskowanie |
| `List<T>`, `Dict<K, V>`, `Set<T>` | kolekcje z kontrolą typu elementów |
| `con(...) { }` | konstruktor, bazowy przez `super().con(...)` |
| `for i in 1 to 10`, `0 to 100 step 5`, `range(0, n)` | zakres domknięty (`to`) albo jak w Pythonie, bez końca (`range`) |
| `x ^ 2`, `a xor b`, `1 << 20` | potęga (alias `**`), XOR bitowy, przesunięcie bitowe |
| `private x: T`, `static n = 0`, `readonly id: int`, `prop p: T { get; set; }` | modyfikatory dostępu, pola statyczne, tylko do odczytu, właściwości |
| `x => x * 2`, `(a, b) => a + b` | lambdy jak w C# (także `lambda x => ...`) |
| `3 + 4i`, `b"\x00\xff"`, `0 to 1 step 0.25` | liczby zespolone, bajty, zakresy zmiennoprzecinkowe |
| `test "opis" { assert(...); }` | testy uruchamiane przez `axiom test` |
| `mat[1, 2; 3, 4]`, `A * B`, `A .* B`, `solve(A, b)` | macierze jak w MATLAB (indeksy od 0), wykresy: `import wykres` |
| `fun f() needs net, db { }` | zależności funkcji widoczne w jej nagłówku; użycie bez deklaracji to błąd |
| `mut x: T`, `move x: T`, `move x` | parametr zmieniany, parametr przejmowany, oddanie zmiennej (sprawdzane przed uruchomieniem) |
| `test "opis" (xs: List<int>) { ... }` | test własności: losowe dane i najprostszy przykład błędu |
| `@cuda fun f(mut x: buffer<f32>) { ... }` | kernel na kartę NVIDIA, uruchamiany przez `await cuda.launch(f, grid = 4)(x)`; nigdy nie liczy na CPU |
| `;` | koniec instrukcji (przed `}` można pominąć) |

## Gotowe pliki

Archiwa dla Windows x64, Linux x64 (glibc 2.35 lub nowsza) i macOS na procesorach Apple są na stronie
[Releases](https://github.com/ATSP5/Axiom/releases). Po rozpakowaniu: `bin/axiom examples/hello.ax`. Pliki nie są podpisane;
jeśli macOS blokuje program, wpisz `xattr -d com.apple.quarantine bin/axiom`. Kompilatora C++ wymagają tylko funkcje `@jit`.

## Budowanie ze źródeł (Windows)

```bat
build.bat
bin\axiom.exe examples\hello.ax
bin\axiom.exe                       :: konsola interaktywna
```

Wymagane: Visual Studio 2022/2026 z komponentem „Desktop development with C++”.
Na Linux/macOS: `cmake -B build && cmake --build build` (wynik: `bin/axiom`).

## Polecenia

```powershell
bin\axiom.exe plik.ax [arg...]        # uruchomienie skryptu (także: axiom run plik.ax)
bin\axiom.exe                         # konsola: historia (strzałki), Tab, %time wyrażenie
bin\axiom.exe check [--fix] plik.ax   # składnia, własność i zależności bez uruchamiania (--fix dopisuje needs i mut)
bin\axiom.exe needs plik.ax           # czego potrzebują funkcje: net, db, fs, proc, env, ffi
bin\axiom.exe test [plik|katalog]     # bloki test "..." { } (--filter tekst, --junit raport.xml, --trials N, --seed N)
bin\axiom.exe fmt [--check] plik.ax   # formatter (axfmt)
bin\axiom.exe doc plik.ax -o doc.md   # dokumentacja z komentarzy ## (axdoc)
bin\axiom.exe migrate skrypt.py       # konwersja z Pythona (z raportem miejsc do poprawy)
bin\axiom.exe migrate skrypt.m        # konwersja z MATLAB-a / Octave (jw.)
bin\axiom.exe --lang=pl plik.ax       # komunikaty po polsku (albo AXIOM_LANG=pl); domyślnie są angielskie
```

Skrypty interaktywne (np. `examples\guessing_game.ax`, które używa `input`) uruchamiaj w terminalu,
bo potrzebują wejścia z klawiatury.

## VS Code

```powershell
powershell -ExecutionPolicy Bypass -File tools\install-vscode.ps1
```

Skrypt instaluje rozszerzenie `tools/vscode-axiom` (usuwa też starą, ręcznie skopiowaną wersję).
Po ponownym uruchomieniu VS Code i otwarciu folderu projektu (**File → Open Folder…**) działają:

- podświetlanie składni i fragmenty kodu (`fun`, `class`, `prop`, `test`, `from`...),
- **serwer języka** (`axiom lsp`): błędy składni na bieżąco, podpowiedzi (Ctrl+Spacja, po kropce),
  podgląd dokumentacji `##` po najechaniu, przejdź do definicji (F12), znajdź użycia (Shift+F12),
  zmiana nazwy (F2), konspekt pliku, formatowanie (Shift+Alt+F),
- **debugger** (`axiom dap`): F5 na pliku `.ax`, punkty przerwania (także warunkowe), krokowanie
  (F10/F11/Shift+F11), stos wywołań, zmienne z rozwijaniem list i obiektów, konsola debugowania,
- polecenia (Ctrl+Shift+P): *Axiom: Run Current File*, *Run Tests*, *Interactive Console (REPL)*,
- zadania z `.vscode/tasks.json`: **Ctrl+Shift+B** uruchamia bieżący plik (błędy składni trafiają do
  panelu *Problems*), a *Terminal → Run Task…* oferuje testy, formatowanie, budowanie interpretera
  i instalację rozszerzenia.

Rozszerzenie szuka `bin\axiom.exe` w otwartym folderze. Poza tym projektem ustaw w ustawieniach
`axiom.path` na pełną ścieżkę do `axiom.exe`.

### Testy

```powershell
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1           # testy interpretera
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1 -Update   # nadpisanie plików .out
bin\axiom.exe test lib                                                 # testy w języku Axiom
```

Na GitHubie testy uruchamia `.github/workflows/ci.yml` (Windows, Linux, macOS).

## Dokumentacja

- [docs/spec.md](docs/spec.md): specyfikacja języka (z oznaczeniem rzeczy planowanych); [skrót po angielsku](docs/spec.en.md)
- [docs/grammar.ebnf](docs/grammar.ebnf): gramatyka
- [docs/implementacja.md](docs/implementacja.md): co działa i jakie są ograniczenia

## Przykłady

Komentarze i nazwy w przykładach są po angielsku.

| Plik | Co pokazuje |
|---|---|
| `examples/hello.ax` | pierwszy skrypt |
| `examples/linq.ax` | zapytania LINQ: składnia zapytań, metod, wariant równoległy |
| `examples/classes.ax` | `struct`, `enum` z danymi, `match`, wyjątki, `con`/`met`/`fun`, pola bez `this.`, dziedziczenie |
| `examples/members.ax` | modyfikatory dostępu, właściwości, `static`, `readonly`, przeciążanie, testy |
| `examples/guessing_game.ax` | interaktywna gra (`input`, `random`, `main`) |
| `examples/generics.ax` | `List<T>`, `Dict<K, V>`, klasy i funkcje generyczne, wnioskowanie, ograniczenia |
| `examples/numbers.ax` | liczby zespolone, zakresy zmiennoprzecinkowe, bajty |
| `examples/matrices.ax` | macierze, układ równań, regresja, wykres SVG |
| `examples/tour.ax` | przegląd całego języka w jednym pliku |
| `examples/cuda.ax` | kernel GPU: zbiór Mandelbrota na karcie NVIDIA |
| `examples/cuda_reduction.ax` | GPU: suma w blokach (pamięć wspólna, bariera), histogram z atomikami, wyjątek z karty |
| `examples/cuda_streams.ax` | GPU: tensory w kernelach, własne strumienie, wiele kart |
| `examples/tensors.ax` | tensory na CPU i GPU: wycinki, redukcje, regresja liniowa |
| `examples/log_report.ax` | praktyczny skrypt: pliki, wyrażenia regularne, zapytanie, JSON |
| `examples/native.ax` | `@jit`, `parallel for`, `@parallel` |
| `examples/performance.ax` | ta sama funkcja w interpreterze i jako kod natywny |
| `examples/concurrency.ax` | `spawn`, `async`/`await`, kanały, limit czasu |
| `examples/generators.ax` | generatory, własne wyjątki, właściwości |
| `examples/ownership.ax` | `mut`, `move`, `needs` |
| `examples/tests.ax` | testy i testy własności |

## Status

Działa interpreter z narzędziami (testy, formatter, linter, profiler, dokumentacja, konwerter z Pythona
i MATLAB-a, menedżer pakietów, serwer języka, debugger), a także kompilacja funkcji `@jit` przez C++,
zadania z kanałami i FFI do C. Planowane są JIT całych programów (LLVM)
i most do Pythona. Szczegóły: [docs/implementacja.md](docs/implementacja.md).

## Licencja

[MIT](LICENSE)
