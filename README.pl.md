# Axiom

[English](README.md) | **Polski**

Język skryptowy wysokiej wydajności o ergonomii Pythona (JIT/AOT przez LLVM, GPU przez MLIR/CUDA,
współbieżność wbudowana w język, bezpośrednie FFI do C/C++), w którym **bloki wyznaczają
nawiasy klamrowe `{ }`**, a **instrukcje kończy średnik `;`** (jak w C#). Wcięcia i nowe linie
nie mają znaczenia.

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
| `;` | koniec instrukcji (przed `}` można pominąć) |

## Słowa kluczowe

### Zastrzeżone (nie mogą być nazwami zmiennych)

| Słowo | Co robi | Przykład |
|---|---|---|
| `fun` | definiuje funkcję (w klasie — funkcję statyczną); `fun(T)` podaje typ wyniku | `fun(int) kw(x: int) { return x * x; }` |
| `met` | definiuje metodę klasy; obiekt jest dostępny jako `this` (pola także bez `this.`) | `met Reset() { ile = 0; }` |
| `con` | konstruktor klasy; bazowy wywołuje się przez `super().con(...)` | `con(v: T) { wartosc = v; }` |
| `def` | zarezerwowane — kompilator podpowiada, by użyć `fun` / `met` / `con` | — |
| `class` | klasa (dziedziczenie, generyki, modyfikatory dostępu) | `class Pies(Zwierze) { ... }` |
| `struct` | struktura — typ wartościowy z polami | `struct Punkt { x: f64; y: f64; }` |
| `enum` | wyliczenie, także z danymi (warianty) | `enum Wynik<T, E> { Ok(T), Blad(E) }` |
| `interface` | interfejs (sprawdzany strukturalnie) | `interface Rysowalny { met rysuj(); }` |
| `this` | bieżący obiekt w metodzie | `this.ile = start;` |
| `pub` | jawne oznaczenie publicznej deklaracji (domyślnie wszystko jest publiczne) | `pub fun api() { }` |
| `const` | stała — przypisanie raz, bez zmiany | `const N = 100;` |
| `if` / `elif` / `else` | instrukcja warunkowa; `if` jest też wyrażeniem | `x = if a > b { a } else { b };` |
| `while` | pętla z warunkiem | `while (n > 0) { n -= 1; }` |
| `for` / `in` | pętla po kolekcji, zakresie lub generatorze | `for i in 0 to 9 { }` |
| `do` | blok-wyrażenie: wartość ostatniego wyrażenia w bloku | `y = do { a = 2; a * a };` |
| `break` / `continue` | wyjście z pętli / następna iteracja, także z etykietą | `zewn: for ... { break zewn; }` |
| `return` | zwraca wynik funkcji | `return x + 1;` |
| `pass` | pusta instrukcja | `if gotowe { pass; }` |
| `match` / `case` | dopasowanie wzorców (wartości, krotki, warianty enum, strażnicy `if`) | `match w { case Wynik.Ok(v) => print(v), case _ => print("?") }` |
| `try` / `except` / `finally` | obsługa wyjątków (`except*` dla grup, `else`) | `try { ... } except ValueError as e { ... }` |
| `catch` | zarezerwowane (używaj `except`) | — |
| `raise` | zgłasza wyjątek (`raise X from Y`) | `raise ValueError("zły argument");` |
| `with` | menedżer kontekstu (`__enter__` / `__exit__`) | `with open("a.txt") as f { ... }` |
| `defer` | wykonuje instrukcję przy wyjściu z bloku (jak w Go) | `defer f.close();` |
| `import` / `from` / `as` | import modułu, wybranych nazw, alias; `import c "x.h"`, `import py "numpy"` | `from math import sqrt;` |
| `global` / `nonlocal` | przypisanie do zmiennej modułu / funkcji zewnętrznej | `global licznik;` |
| `lambda` | funkcja anonimowa (słowo można pominąć: `x => x * 2`) | `lambda x => x + 1` |
| `yield` | zwraca kolejny element z generatora (leniwie) | `yield i * i;` |
| `async` / `await` | funkcja asynchroniczna / czekanie na wynik zadania | `wynik = await pobierz(url);` |
| `spawn` | uruchamia wywołanie jako lekkie zadanie (`Task`) | `t = spawn licz(10);` |
| `parallel` | równoległa pętla lub zapytanie (pula wątków) | `parallel for i in 0 to n reduce(+: s) { s += i; }` |
| `extern` | deklaracja funkcji z biblioteki C (FFI) | `extern "C" from "c" { fun(f64) cos(x: f64); }` |
| `unsafe` | blok / funkcja z operacjami na surowej pamięci (FFI) | `unsafe { ffi.write(p, b"Ax\x00"); }` |
| `and` / `or` / `not` | operatory logiczne | `if a and not b { }` |
| `xor` | alternatywa wykluczająca (bitowa) | `a xor b` |
| `is` | test tożsamości / typu (`is not`) | `if x is none { }` |
| `in` | test przynależności (`not in`), także w `for` | `if 3 in lista { }` |
| `true` / `false` / `none` | wartości logiczne i brak wartości (aliasy `True`, `False`, `None`) | `ok = true;` |

### Kontekstowe (słowa kluczowe tylko w swoim miejscu)

| Słowo | Gdzie | Co robi |
|---|---|---|
| `to`, `step` | zakresy | `1 to 10` — zakres domknięty, `step` — krok (`0 to 1 step 0.25`) |
| `private`, `protected`, `public` | składowe klasy | modyfikatory dostępu |
| `static`, `readonly` | pola klasy | pole wspólne dla klasy / ustawiane tylko w konstruktorze |
| `prop`, `get`, `set`, `init` | właściwości | `prop wiek: int { get; private set; }` |
| `type` | deklaracja | alias typu: `type Liczba = int \| float;` |
| `where` | generyki, zapytania | ograniczenia typów (`where T: Porównywalny`) / filtr w zapytaniu |
| `from`, `where`, `let`, `orderby`, `asc`, `desc`, `join`, `on`, `equals`, `group`, `by`, `into`, `select`, `skip`, `take`, `distinct` | zapytania LINQ | `from o in osoby where o.wiek > 18 orderby o.nazwisko select o.imie` |
| `reduce` | `parallel for` | redukcja wyników wątków: `reduce(+: suma)`, `reduce(max: m)` |
| `test` | poziom modułu | blok testu: `test "dodawanie" { assert(1 + 1 == 2); }` |
| `del` | instrukcja | usuwa element / pole: `del lista[0];` |
| `mat` | wyrażenie | literał macierzy: `mat[1, 2; 3, 4]` |
| `end` | indeks macierzy | ostatni indeks: `A[end, 0]` |
| `fn` | typ | typ funkcji: `fn(int) -> int` |
| `c`, `py` | `import` | `import c "nagłówek.h" as lib`, `import py "numpy" as np` |
| `_` | wzorce, lambdy | wzorzec „cokolwiek” w `match`, skrót lambdy w zapytaniach (`select(_.wiek)`) |

### Dekoratory wbudowane

| Dekorator | Co robi |
|---|---|
| `@jit` | kompiluje funkcję do kodu natywnego przy pierwszym wywołaniu (osobno dla każdej kombinacji typów); opcje `strict`, `check`, `fast`, `backend = "llvm" / "c++"` |
| `@aot` | kompiluje od razu, przy definicji (wymaga adnotacji typów) |
| `@parallel` | funkcja elementowa: wywołana z macierzą liczy każdy element równolegle |
| `@inline` | wskazówka wstawienia funkcji w kodzie natywnym |
| `@cuda` | kernel GPU uruchamiany przez `cuda.launch(k, grid = ..., block = ...)(args)` |

## Instrukcja obsługi

### 1. Instalacja

1. Zainstaluj Visual Studio 2022+ z komponentem „Desktop development with C++” (Linux/macOS: CMake i kompilator C++20).
2. Zbuduj interpreter: `build.bat` (Linux/macOS: `cmake -B build && cmake --build build`). Wynik: `bin\axiom.exe`.
3. (Opcjonalnie) rozszerzenie VS Code: `powershell -ExecutionPolicy Bypass -File tools\install-vscode.ps1`.
4. (Opcjonalnie) dodaj katalog `bin` do zmiennej PATH, aby wywoływać po prostu `axiom`.

### 2. Pierwszy program

Utwórz plik `witaj.ax`:

```axiom
fun main() {
    imie = input("Jak masz na imię? ");
    print(f"Cześć, {imie}!");
    suma = 0;
    for i in 1 to 10 { suma += i; }
    print("Suma 1..10 =", suma);
}
```

Uruchom: `axiom witaj.ax`. Funkcja `main` jest wywoływana automatycznie (jeśli istnieje);
instrukcje na poziomie pliku wykonują się od góry. Każda instrukcja kończy się `;`, bloki to `{ }`.

### 3. Konsola interaktywna

`axiom` bez argumentów otwiera REPL: historia (strzałki), uzupełnianie (Tab), pomiar czasu
(`%time wyrażenie`). Wyrażenie bez średnika wypisuje swoją wartość.

### 4. Projekt i pakiety

```powershell
axiom new aplikacja            # katalog z axiom.toml, src/main.ax, tests/
cd aplikacja
axiom run                      # uruchamia src/main.ax
axiom test                     # bloki test "..." { } z katalogu tests
axiom add narzedzia --path ../narzedzia          # zależność lokalna
axiom add json5 --git https://github.com/x/json5-ax --tag v1.0
axiom add wektory@^1.2         # zależność z rejestru pakietów
axiom publish                  # publikacja projektu w rejestrze (AXIOM_REGISTRY albo ~/.axiom/rejestr)
axiom search wektor            # wyszukiwanie w rejestrze
axiom build src/main.ax -o app.exe   # samodzielny plik wykonywalny
```

### 5. Szybki kod: JIT, wątki, GPU

```axiom
@jit
fun pi(n: int) {
    s = 0.0;
    parallel for i in 0 to n - 1 reduce(+: s) { x = (i + 0.5) / n; s += 4.0 / (1.0 + x * x); }
    return s / n;
}
print(pi(10_000_000), jit_status(pi));   # "native" — skompilowane
```

- `jit_status(f)` / `jit_info(f)` mówią, czy funkcja działa natywnie i dlaczego nie (np. nieobsługiwana
  konstrukcja — wtedy wykonuje ją interpreter, wynik jest ten sam).
- Backend wybiera się zmienną `AXIOM_BACKEND=llvm|c++|auto`; LLVM wskazuje `AXIOM_LLVM` (plik `LLVM-C.dll`
  albo katalog), kompilator C++ jest wykrywany sam. `jit_backends()` pokazuje, co jest dostępne.
- Liczbę wątków ustawia `AXIOM_THREADS`.
- GPU: kernele `@cuda` i tensory — przykład w `examples/gpu.ax`. Potrzebny sterownik NVIDIA i CUDA
  Toolkit (NVRTC); bez nich (albo z `AXIOM_GPU=emulate`) GPU jest emulowane na CPU.

### 6. Python i C

```axiom
import py "statistics" as st;            # moduły Pythona (AXIOM_PYTHON wskazuje instalację)
print(st.mean([1, 2, 3, 4]));
import c "math.h" as cm;                 # funkcje z nagłówków C
```

### 7. Narzędzia

| Polecenie | Do czego |
|---|---|
| `axiom check plik.ax` | sprawdzenie składni bez uruchamiania |
| `axiom fmt plik.ax` | formatowanie kodu (`--check` w CI) |
| `axiom lint plik.ax` | ostrzeżenia o podejrzanym kodzie |
| `axiom doc plik.ax -o doc.md` | dokumentacja z komentarzy `##` |
| `axiom prof plik.ax` | profiler: czas i liczba wywołań funkcji |
| `axiom migrate skrypt.py` | konwersja z Pythona (także `.m` z MATLAB-a) |
| `axiom --lang=en plik.ax` | komunikaty po angielsku |

### 8. Typowe błędy

| Komunikat | Przyczyna |
|---|---|
| `brak ';' na końcu instrukcji` | każda instrukcja kończy się średnikiem (poza ostatnią przed `}`) |
| `słowo 'def' nie istnieje w Axiom` | funkcje definiuje się przez `fun`, metody przez `met` |
| `wymiary muszą być liczbami całkowitymi` | `/` zawsze daje liczbę zmiennoprzecinkową — do dzielenia całkowitego służy `//` |
| `jit_status: interpreter: ...` | funkcja `@jit` używa konstrukcji spoza podzbioru kompilowanego — działa, ale wolniej |

## Szybki start (Windows)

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
bin\axiom.exe check plik.ax           # tylko sprawdzenie składni
bin\axiom.exe test [plik|katalog]     # bloki test "..." { } (--filter tekst, --junit raport.xml)
bin\axiom.exe fmt [--check] plik.ax   # formatter (axfmt)
bin\axiom.exe doc plik.ax -o doc.md   # dokumentacja z komentarzy ## (axdoc)
bin\axiom.exe migrate skrypt.py       # konwersja z Pythona (z raportem miejsc do poprawy)
bin\axiom.exe migrate skrypt.m        # konwersja z MATLAB-a / Octave (jw.)
bin\axiom.exe --lang=en plik.ax       # komunikaty po angielsku (albo AXIOM_LANG=en)
```

Skrypty interaktywne (np. `examples\zgadywanka.ax`, które używa `input`) uruchamiaj w terminalu,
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
- polecenia (Ctrl+Shift+P): *Axiom: uruchom bieżący plik*, *uruchom testy*, *konsola interaktywna*,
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

- [docs/spec.md](docs/spec.md): specyfikacja języka (z oznaczeniem rzeczy planowanych)
- [docs/grammar.ebnf](docs/grammar.ebnf): gramatyka
- [docs/implementacja.md](docs/implementacja.md): co działa (etapy 1–6) i jakie są ograniczenia

## Przykłady

| Plik | Co pokazuje |
|---|---|
| `examples/hello.ax` | pierwszy skrypt |
| `examples/linq.ax` | zapytania LINQ: składnia zapytań, metod, wariant równoległy |
| `examples/klasy.ax` | `struct`, `enum` z danymi, `match`, wyjątki, `con`/`met`/`fun`, pola bez `this.`, dziedziczenie |
| `examples/skladowe.ax` | modyfikatory dostępu, właściwości, `static`, `readonly`, przeciążanie, testy |
| `examples/zgadywanka.ax` | interaktywna gra (`input`, `random`, `main`) |
| `examples/generyki.ax` | `List<T>`, `Dict<K, V>`, klasy i funkcje generyczne, wnioskowanie, ograniczenia |
| `examples/obliczenia.ax` | liczby zespolone, zakresy zmiennoprzecinkowe, bajty |
| `examples/macierze.ax` | macierze, układ równań, regresja, wykres SVG |
| `examples/gpu.ax` | tensory, kernele `@cuda`, pamięć współdzielona, zapytanie na GPU (bez GPU: emulacja) |
| `examples/python.ax` | most do Pythona: `import py "statistics" as st`, obiekty i kod Pythona |
| `examples/pokaz.ax` | przegląd całej specyfikacji |

## Status

| Etap | Stan |
|---|---|
| 1. Axiom Core | interpreter, biblioteka standardowa, narzędzia (testy, formatter, dokumentacja, konwerter z Pythona, LSP, debugger) |
| 2. Native Compiler | `@jit` / `@aot` → LLVM IR (ORC LLJIT albo `clang`) lub C++, FFI (`import c "…"`, `extern "C"`) |
| 3. JIT | specjalizacja typów, pamięć podręczna `.axcache`, fuzja zapytań LINQ w jedną pętlę |
| 4. Parallel Runtime | pula wątków z podkradaniem pracy, `parallel for … reduce`, `.par()`, planista zadań |
| 5. GPU Runtime | tensory, `@cuda` → NVRTC → CUDA Driver API, `cuda.launch` jako `Task`, zapytania na GPU, emulacja bez GPU |
| 6. Ekosystem | rejestr pakietów (`axiom publish / search / add`), most do Pythona (`import py`), profiler (`axiom prof`) |

Szczegóły i ograniczenia: [docs/implementacja.md](docs/implementacja.md).
