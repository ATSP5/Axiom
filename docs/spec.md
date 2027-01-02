# Axiom — specyfikacja języka (wersja robocza 0.1)

> Język skryptowy wysokiej wydajności o ergonomii Pythona, projektowany od początku pod JIT, AOT, SIMD,
> współbieżność i GPU (wariant „C z ergonomią B” z dokumentu koncepcyjnego).
>
> **Najważniejsze różnice składniowe względem Pythona:** bloki kodu wyznaczają nawiasy klamrowe `{ }`
> (jak w C++), **instrukcje kończy średnik `;`** (jak w C#), a wcięcia i nowe linie nie mają żadnego
> znaczenia składniowego. Funkcje deklaruje się słowem `fun`, metody `met`, konstruktory `con`, a obiekt
> bieżący jest dostępny jako niejawne `this` (jak w C#), bez pythonowego parametru `self`.

Rozszerzenie plików: `.ax`. Kodowanie źródeł: UTF-8.

> **Stan implementacji (interpreter etapu 1, wersja 0.3).** Specyfikacja opisuje język docelowy.
> Fragmenty oznaczone **„planowane”** jeszcze nie działają: składnia jest zwykle przyjmowana, ale wykonanie
> zgłasza `NotImplementedError` albo działa w uproszczeniu (np. `parallel for` w interpreterze liczy sekwencyjnie). Wyjątkiem jest `@cuda`:
> bez karty NVIDIA kernel zgłasza `CudaError`, nigdy nie liczy zastępczo na CPU.
>
> | Działa | Planowane |
> |---|---|
> | Bloki `{ }` i `;`, typy w czasie wykonania, generyki (także `where`, `T: A + B`, wnioskowanie `Box(5)`), przeciążanie (8.1), klasy z `private`/`protected`, właściwościami, `static`, `readonly`, `record` i `with` (9.2a), `enum`, `match`, wyjątki (z `except*`), moduły i pakiety z `axiom.toml` (11), LINQ, `complex`, `bytes`, `int` dowolnej precyzji, leniwe generatory, zakresy, bloki `test` i testy własności (22.1), własność `mut`/`move` (8.2), zależności `needs` (8.3), `@jit`/`@aot`/`@parallel` dla funkcji typowanych (12), `axiom build`, zadania `spawn`/`async`/`await` z kanałami i synchronizacją (13), FFI do C (17), macierze i numeryka (23), kernele `@cuda` (15), tensory na CPU i kartach NVIDIA (16), narzędzia (22) | Bytecode + VM, JIT całych programów (LLVM), wielowątkowe wykonywanie kodu interpretowanego (13), fuzja zapytań i zapytania na GPU (14.6–14.7), most do Pythona (17.5), RC z wykrywaniem cykli (18), rejestr pakietów, sprawdzanie typów przed uruchomieniem |

---

## Spis treści

1. [Zasady projektowe](#1-zasady-projektowe)
2. [Struktura leksykalna](#2-struktura-leksykalna)
3. [Bloki, instrukcje i średniki](#3-bloki-instrukcje-i-średniki)
4. [Zmienne i zasięgi](#4-zmienne-i-zasięgi)
5. [System typów](#5-system-typów)
6. [Wyrażenia i operatory](#6-wyrażenia-i-operatory)
7. [Instrukcje sterujące](#7-instrukcje-sterujące)
8. [Funkcje](#8-funkcje)
9. [Klasy, struktury, interfejsy](#9-klasy-struktury-interfejsy)
10. [Wyjątki](#10-wyjątki)
11. [Moduły i pakiety](#11-moduły-i-pakiety)
12. [Tryby wykonania: interpreter, JIT, AOT](#12-tryby-wykonania-interpreter-jit-aot)
13. [Współbieżność: task, parallel, async](#13-współbieżność-task-parallel-async)
14. [Zapytania (LINQ): filtrowanie i transformacje](#14-zapytania-linq-filtrowanie-i-transformacje)
15. [GPU / CUDA](#15-gpu--cuda)
16. [Tensory i bufory](#16-tensory-i-bufory)
17. [FFI — biblioteki natywne](#17-ffi--biblioteki-natywne)
18. [Model pamięci](#18-model-pamięci)
19. [Architektura implementacji](#19-architektura-implementacji)
20. [Różnice względem Pythona — ściąga](#20-różnice-względem-pythona--ściąga)
21. [Plan rozwoju](#21-plan-rozwoju)
22. [Testy i narzędzia](#22-testy-i-narzędzia)
23. [Obliczenia macierzowe i wykresy](#23-obliczenia-macierzowe-i-wykresy)
24. [Biblioteka standardowa](#24-biblioteka-standardowa)

---

## 1. Zasady projektowe

1. **Ergonomia Pythona.** `class`, dekoratory, `for x in ...`, listy składane, adnotacje typów,
   `async/await`: wszystko wygląda znajomo.
2. **Struktura jak w C#.** Bloki wyznacza `{ }`, nie wcięcie, a instrukcję kończy `;`, nie nowa linia.
   Kod można dowolnie formatować, wklejać, generować i minifikować bez ryzyka zmiany znaczenia.
3. **Typowanie stopniowe.** Kod bez typów jest dynamiczny. Kod z typami jest statycznie sprawdzany
   i kompilowany do kodu natywnego. Oba style współistnieją w jednym pliku.
4. **Wydajność bez przepisywania.** Ten sam kod działa w interpreterze, przez JIT lub po kompilacji AOT.
5. **Jeden model wykonania** dla CPU, wątków, zadań asynchronicznych i GPU.
6. **Bezpośredni dostęp do natywnych bibliotek** przez C ABI, bez ręcznych wrapperów.
7. **Jawne regiony obliczeniowe.** Kompilator nie zgaduje, co da się przenieść na GPU. Programista oznacza
   to jawnie (`@cuda`, `@parallel`, `parallel for`).

---

## 2. Struktura leksykalna

### 2.1 Komentarze

```axiom
# komentarz liniowy (jak w Pythonie)

/* komentarz blokowy,
   może obejmować wiele linii,
   /* i może być zagnieżdżony */ */

## komentarz dokumentacyjny (docstring) — dołączany do następnej deklaracji
```

Komentarze dokumentacyjne `##` zastępują pythonowe docstringi. Narzędzie `axdoc` zbiera je
z kolejnych linii poprzedzających `fun`, `met`, `con`, `class`, `struct` itd.

### 2.2 Identyfikatory

`[A-Za-z_][A-Za-z0-9_]*` oraz litery Unicode (kategoria XID). Wielkość liter ma znaczenie.

### 2.3 Słowa kluczowe

```
and       as        async     await     break     by        case      catch*
class     con       const     continue  def*      defer     do        elif
else      enum      except    extern    false     finally   for       from
fun       global    if        import    in        interface is        lambda
match     met       nonlocal  none      not       or        parallel  pass
pub       raise     reduce    return    spawn     struct    this      true
try       type      unsafe    while     with      xor       yield
```

`catch` jest zarezerwowane, ale nieużywane (w Axiom stosuje się `except`). `def` jest zarezerwowane
tylko po to, by kompilator podpowiadał `fun`/`met`/`con` przy kodzie przeniesionym z Pythona.

Słowa kontekstowe (kluczowe tylko wewnątrz zapytań, patrz 14.2): `where`, `select`, `orderby`, `join`,
`on`, `equals`, `into`, `group`, `let`, `asc`, `desc`, `take`, `skip`, `distinct`. Kontekstowe są też:
`to`, `step` (zakresy), `private`, `protected`, `public`, `static`, `readonly`, `prop`, `get`, `set`
(składowe klasy, 9.1–9.4), `mut`, `move` (8.2), `needs` (8.3), `where` po nagłówku generycznym (5.3) i `test` przed tekstem (22.1).
Poza tymi miejscami można ich używać jako zwykłych nazw.
`true`, `false` i `none` pisze się małą literą. `True`, `False` i `None` są dozwolone jako aliasy
ułatwiające migrację, a formatter zamienia je na małe litery.

### 2.4 Literały

```axiom
42          1_000_000      0xFF      0o755      0b1010        # int (domyślnie i64 / dynamiczny int)
3.14        1e-9           2.5f32    10i32      255u8         # sufiksy typu
"tekst"     'tekst'        """wiele
linii"""
f"x = {x}"  r"C:\surowy"   b"bajty"                           # f-stringi, surowe, bajtowe
$"x = {x}"                                                    # interpolacja jak w C# (= f-string)
4i          2.5j           3 + 4i                             # liczby urojone / zespolone (5.5)
true  false  none
[1, 2, 3]                                                     # lista
(1, "a")    (1,)                                              # krotka
(x = 1, y = 2)                                                # krotka nazwana (rekord anonimowy)
{"a": 1, "b": 2}                                              # słownik
{:}                                                           # pusty słownik
set{1, 2, 3}                                                  # zbiór (patrz 3.6)
```

### 2.5 Operatory i interpunkcja

```
+  -  *  /  //  %  ^  @             # ^ = potęga (alias **), @ = mnożenie macierzowe
&  |  xor  ~  <<  >>                # bitowe: AND, OR, XOR (słowo kluczowe), NOT, przesunięcia
== != <  >  <= >=
=  += -= *= /= //= %= ^= **= @= &= |= <<= >>=  :=   # ^= to potęgowanie w miejscu
->  =>  .  ,  :  ;  ?  ?.  ??  ...
to  step                            # zakresy: 1 to 10, 0 to 100 step 5 (słowa kontekstowe)
( ) [ ] { }
```

---

## 3. Bloki, instrukcje i średniki

To najważniejszy rozdział, bo tutaj Axiom odchodzi od Pythona.

### 3.1 Bloki

Blok to ciąg instrukcji ujęty w `{ }`. **Każda** instrukcja złożona (`if`, `elif`, `else`, `while`,
`for`, `fun`, `met`, `con`, `class`, `try`, `with`, `match`...) wymaga bloku w klamrach. Nie ma formy
„jednej instrukcji bez klamer” jak w C, co eliminuje błędy typu *dangling else* i *goto fail*.

```axiom
fun(int) silnia(n: int) {
    if n <= 1 {
        return 1;
    }
    return n * silnia(n - 1);
}
```

Warunki **nie wymagają** nawiasów okrągłych (jak w Pythonie, Go i Rust), ale można ich użyć.

### 3.2 Wcięcia nie mają znaczenia

Poniższe fragmenty są równoważne:

```axiom
if x > 0 { print("dodatnie") } else { print("niedodatnie") }

if x > 0 {
print("dodatnie");
} else {
        print("niedodatnie");
}
```

Oficjalny formatter `axfmt` ustala styl kanoniczny: 4 spacje, klamra otwierająca w tej samej linii
(styl K&R). Kompilator akceptuje jednak dowolny układ.

### 3.3 Koniec instrukcji: średnik

Instrukcję prostą (przypisanie, wywołanie, `return`, `raise`, `break`, `import`, deklarację pola...)
kończy **średnik `;`**, jak w C#. Znak nowej linii jest zwykłym białym znakiem i niczego nie kończy.

```axiom
a = 1; b = 2; c = a + b;
print(c);
```

Średnika **nie stawia się** po instrukcji złożonej, która kończy się klamrą (`if`, `while`, `for`,
`fun`, `met`, `con`, `class`, `try`, `match`...). Wyjątek dla wygody: instrukcję stojącą tuż przed `}`
można zostawić bez średnika, więc `{ return x + 1 }` jest poprawne. Przypisanie, którego wartością jest
blok (`x = if ... { } else { };`, `x = do { ... };`, `x = match v { ... };`), to instrukcja prosta
i kończy się średnikiem.

W konsoli interaktywnej (REPL) średnik po ostatniej instrukcji można pominąć.

Brak średnika jest błędem składni zgłaszanym w miejscu, gdzie średnik powinien stać:

```
plik.ax:1:6: błąd składni: brak ';' na końcu instrukcji (dalej: 'print')
```

### 3.4 Instrukcja na wielu liniach

Ponieważ nowa linia nic nie znaczy, instrukcję można dowolnie łamać: w nawiasach, po operatorze,
przed operatorem i przed `.metoda()`. Instrukcja trwa do najbliższego `;`.
Odwrotny ukośnik `\` na końcu linii nie jest potrzebny i jest niedozwolony.

```axiom
wynik = oblicz(a,
               b,
               c);

suma = a +
       b +
       c;

dane = wczytaj("plik.csv")
    .filtruj(lambda w => w.wiek > 18)
    .sortuj(by = "nazwisko");
```

### 3.5 Położenie klamry otwierającej

Klamra może stać w tej samej linii co nagłówek (K&R) albo w następnej (Allman):

```axiom
fun f(x)
{
    return x;
}
```

`else`, `elif`, `except` i `finally` mogą stać po `}` w tej samej albo w następnej linii.

### 3.6 Niejednoznaczność `{` — blok czy słownik?

Ponieważ `{` otwiera blok, obowiązują trzy reguły:

1. **Na początku instrukcji** `{` zawsze otwiera blok (zagnieżdżony zasięg, jak w C++).
2. **W pozycji wyrażenia** `{` otwiera literał słownika. Pusty słownik zapisuje się `{:}`,
   bo `{}` w pozycji wyrażenia jest błędem (nie wiadomo, czy to pusty blok, czy słownik).
   Zbiór zapisuje się `set{...}`, a pusty zbiór `set{}`.
3. **W nagłówku** `if`/`elif`/`while`/`for`/`match`/`with` pierwsza klamra na najwyższym poziomie
   zagnieżdżenia zawsze rozpoczyna ciało instrukcji. Słownik w warunku trzeba ująć w nawiasy:

```axiom
if (klucz in {"a": 1, "b": 2}) {    # nawiasy wymagane
    ...;
}
```

### 3.7 Pusty blok

`{ }` jest poprawnym pustym blokiem, więc `pass` nie jest potrzebne (pozostaje dozwolone dla
czytelności i migracji kodu).

```axiom
class Pusta { }
fun todo() { }
```

### 3.8 Blok jako zasięg

Samodzielny blok tworzy nowy zasięg zmiennych (patrz rozdział 4):

```axiom
{
    tmp = duza_tablica();
    przetworz(tmp);
}   # tmp przestaje istnieć, a zasoby z `defer`/`with` są zwalniane
```

### 3.9 Bloki jako wyrażenia

`if`, `match` oraz bloki mogą być wyrażeniami. Wartością bloku jest wartość jego ostatniego wyrażenia
(zwykle zapisywanego bez średnika tuż przed `}`). Gałęzie `case` w `match` można rozdzielać przecinkami
lub średnikami albo pisać jedną pod drugą:

```axiom
znak = if x > 0 { 1 } elif x < 0 { -1 } else { 0 };

opis = match kod {
    case 200 => "OK"
    case 404 => "Nie znaleziono"
    case _   => "Inny"
};
```

Krótka forma warunkowa w stylu Pythona (`a if c else b`) też jest dostępna.

Samodzielny blok w pozycji wyrażenia poprzedza się słowem `do`, co odróżnia go od literału słownika:

```axiom
wynik = do {
    a = wczytaj();
    a * 2;                   # wartość bloku
};
```

---

## 4. Zmienne i zasięgi

### 4.1 Deklaracja przez przypisanie (jak w Pythonie)

```axiom
x = 10;            # zmienna dynamiczna
x = "hello";       # dozwolone: x jest dynamiczna

a: i32 = 10;       # zmienna statycznie typowana
b: f32 = 12.5;
c: tensor<f32, 1024, 1024>;    # deklaracja bez inicjalizacji: wartość zerowa typu
a = "tekst";       # BŁĄD KOMPILACJI: a ma typ i32
```

### 4.2 Stałe

```axiom
const PI: f64 = 3.141592653589793;
const N = 1024;                 # typ wywnioskowany, wartość znana w czasie kompilacji
```

### 4.3 Zasięgi blokowe (jak w C++)

Ponieważ klamry wyznaczają bloki, wyznaczają też **zasięgi**. Inaczej niż w Pythonie zmienna utworzona
wewnątrz bloku nie jest widoczna poza nim.

Reguła przypisania `nazwa = wartość`:

1. Jeśli `nazwa` istnieje w bieżącym bloku lub w bloku nadrzędnym **tej samej funkcji**, następuje
   przypisanie do tej zmiennej.
2. W przeciwnym razie powstaje nowa zmienna w **bieżącym bloku**.
3. Zmienne z zasięgu globalnego i z funkcji otaczających (domknięcia) są tylko do odczytu, chyba że
   zostaną zadeklarowane przez `global` lub `nonlocal` (jak w Pythonie).
4. Deklaracja z adnotacją typu (`x: T = ...`) zawsze tworzy nową zmienną w bieżącym bloku.
   Przesłonięcie zmiennej z bloku nadrzędnym jest dozwolone, ale generuje ostrzeżenie.

```axiom
fun f(dane) {
    suma = 0;
    for x in dane {
        kwadrat = x * x;        # lokalne dla ciała pętli
        suma += kwadrat;        # modyfikuje `suma` z bloku funkcji
    }
    print(kwadrat);             # BŁĄD: `kwadrat` nie istnieje w tym zasięgu
    return suma;
}
```

Typowy wzorzec z Pythona „przypisz w if, użyj po if” wymaga zadeklarowania zmiennej przed blokiem
albo użycia `if` jako wyrażenia:

```axiom
wynik = none;
if warunek { wynik = 1 } else { wynik = 2 }
# lub
wynik = if warunek { 1 } else { 2 };
```

Zmienna pętli `for` należy do zasięgu ciała pętli i każda iteracja dostaje świeże wiązanie, więc
domknięcia tworzone w pętli działają poprawnie (bez pythonowej pułapki z `lambda` w pętli).

### 4.4 Przypisania wielokrotne i rozpakowanie

```axiom
a, b = b, a;
pierwszy, *reszta = lista;
(x, y), z = ((1, 2), 3);
if (m := wzorzec.dopasuj(tekst)) != none { print(m.grupa(1)) }
```

---

## 5. System typów

### 5.1 Typowanie stopniowe

- Wartość **bez adnotacji** ma typ `dyn`: dynamiczny, sprawdzany w czasie wykonania.
- Wartość **z adnotacją** jest sprawdzana statycznie.
- **Inferencja typów** (Hindley–Milner rozszerzony o podtypowanie lokalne) wyznacza typy zmiennych
  lokalnych w funkcjach typowanych. Kompilator JIT specjalizuje funkcje dynamiczne na podstawie
  typów obserwowanych w czasie wykonania.
- Na granicy `dyn → T` wstawiany jest automatyczny test typu (rzuca `TypeError`).

### 5.2 Typy wbudowane

| Kategoria | Typy |
|---|---|
| Całkowite ze znakiem | `i8 i16 i32 i64 i128` (`i128`: planowane) |
| Całkowite bez znaku | `u8 u16 u32 u64 u128` (`u128`: planowane) |
| Zmiennoprzecinkowe | `f16 bf16 f32 f64` |
| Zespolone | `complex` (= `complex128`, para `f64`), `complex64` (5.5) |
| Inne skalary | `bool`, `char` (punkt kodowy Unicode), `usize`, `isize` |
| Dynamiczne liczby | `int` (dowolnej precyzji, jak w Pythonie; w funkcjach `@jit`: 64 bity), `float` (= f64) |
| Tekst / bajty | `str` (UTF-8, niemutowalny), `bytes` (5.6), `bytearray` (planowane) |
| Kolekcje | `List<T>`, `Dict<K, V>`, `Set<T>`, `Tuple<A, B, ...>` (także `list`, `dict`, `set`, `tuple` bez kontroli elementów) |
| Obliczeniowe | `tensor<T, d1, d2, ...>`, `buffer<T>`, `vec<T, N>` (SIMD) |
| Specjalne | `dyn`, `none`, `never`, `T?` (= `T \| none`), `A \| B` (unia) |
| Funkcyjne | `fn(A, B) -> R` |
| Wskaźnikowe (FFI) | `ptr<T>`, `cstr` — dostępne tylko w `unsafe` |

Zwykłe literały całkowite w kodzie dynamicznym mają typ `int`, a w kontekście typowanym przyjmują typ
oczekiwany (`a: u8 = 200` jest poprawne, `a: u8 = 300` daje błąd kompilacji).

### 5.3 Generyki (jak w C#)

Parametry typu zapisuje się w nawiasach ostrych po nazwie: `class Box<T>`, `struct Para<K, V>`,
`interface Repo<T>`, `enum Wynik<T, E>`, `fun(T) maks<T>(...)`, `met(Box<U>) map<U>(...)`.
Argumenty typu podaje się tak samo: `List<int>`, `Dict<str, List<Osoba>>`, `Box<int>(5)`.

**Kolekcje generyczne.** `List<T>`, `Dict<K, V>` i `Set<T>` to listy, słowniki i zbiory, które
**pilnują typu elementów**. Każde `append`, `insert`, `extend`, `+=`, `x[i] = ...`, `add`,
`update` i `setdefault` sprawdza typ i zgłasza `TypeError`. Konwersje są takie jak przy adnotacjach
(`List<f64>` przyjmuje `int` i zamienia go na `float`), a podklasa pasuje do typu bazowego:

```axiom
liczby = List<int>();
liczby.append(1);
liczby.append("x");                      # TypeError: element List: oczekiwano typu int
osoby = List<Osoba>([Osoba("Ewa")]);
wiek = Dict<str, int>();
wiek["Ewa"] = 30;
macierz = List<List<f64>>();
xs: List<str> = ["a", "b"];              # adnotacja zamienia listę dynamiczną w List<str>
```

Typowana lista nadal jest listą (`isinstance(liczby, list)`), więc działają na niej wszystkie metody
list i zapytania LINQ. Lista bez typu (`[1, 2]`, `list()`) pozostaje dynamiczna.

**Klasy i funkcje generyczne.** Wewnątrz klasy parametr `T` jest zwykłym typem, sprawdzanym
w parametrach, wynikach i polach:

```axiom
class Box<T> {
    wartosc: T;
    con(v: T) { wartosc = v; }
    met(T) get() { return wartosc; }
    met(Box<U>) map<U>(f) { return Box<U>(f(wartosc)); }   # metoda generyczna
}

b = Box<int>(5);
b.get();                                 # 5
Box<int>("x");                           # TypeError: v: oczekiwano typu int (T)
s = b.map<str>(lambda x => f"#{x}");     # Box<str>

fun(T) maks<T>(a: T, b: T) { return a if a > b else b; }
maks(3, 7);                              # T wywnioskowane: int
maks(2.5, 1);                            # T = float (jak w C#: int -> double)
maks<f64>(1, 2);                         # jawny argument typu
maks(1, "a");                            # TypeError: nie można wywnioskować typu T
```

- **Specjalizacja.** `Box<int>` to osobny typ (`type(b).__name__ == "Box<int>"`), pamiętany, więc
  `Box<int> is Box<int>`. Jest podtypem `Box`: `isinstance(b, Box)` i `isinstance(b, Box<int>)` są
  prawdziwe, a `isinstance(b, Box<str>)` fałszywe.
- **Niezmienniczość** jak w C#: `List<int>` nie jest `List<float>`, a `Box<str>` nie przejdzie
  jako parametr `x: Box<int>`.
- **Wnioskowanie.** Przy wywołaniu bez `<...>` typ jest wyznaczany z argumentów zadeklarowanych
  jako `T` lub `List<T>`. Mieszanka `int`/`float` daje `float`, a obiekty różnych klas dają ich
  najbliższą wspólną klasę bazową.
- **Ograniczenia** zapisuje się po dwukropku: `<T: Imienny>`. Argument typu musi być tą klasą, jej
  podklasą albo (dla interfejsu) mieć wymagane metody. Naruszenie jest zgłaszane przy `Box<X>`
  albo przy wywołaniu funkcji. Kilka ograniczeń łączy się znakiem `+` (`<T: Porownywalny + Drukowalny>`),
  a długie listy można przenieść do klauzuli **`where`** jak w C#:

  ```axiom
  fun(T) maks<T>(a: T, b: T) where T: Porownywalny + Drukowalny { ... }
  class Repo<T, K> where T: Encja, K: Klucz { ... }
  ```
- **Wnioskowanie przy konstruktorze.** `Box(5)` tworzy `Box<int>`, a `Para("a", 1.5)` tworzy
  `Para<str, f64>`: argumenty typu są wyznaczane z argumentów konstruktora (`con`) zadeklarowanych jako
  `T` lub `List<T>` (dla `struct` bez `con` — z typów pól). Jeśli czegoś nie da się wywnioskować
  (np. `Box(none)`), obiekt pozostaje dynamiczny (`any`).
- Zapis `[T]` (np. `class Stos[T]`, `list[int]`) pozostaje dozwolony dla zgodności.
  W adnotacji `list[int]` sprawdza elementy przy przekazaniu, ale nie zamienia listy w typowaną.

Generyki są **monomorfizowane** w kodzie skompilowanym (JIT/AOT). W interpreterze (etap 1) typ
specjalizacji jest obiektem w czasie wykonania, a kontrola typów odbywa się podczas wykonywania.

### 5.4 Aliasy i typy wyliczeniowe

```axiom
type Macierz = tensor<f32, ?, ?>;       # ? = wymiar znany dopiero w czasie wykonania

enum Kolor { Czerwony, Zielony, Niebieski }

enum Wynik<T, E> {                       # typ algebraiczny
    Ok(T)
    Blad(E)
}

Wynik<f64, str>.Ok(2.5);                 # warianty specjalizacji sprawdzają typy (Ok("x") -> TypeError)
```

### 5.5 Liczby zespolone

```axiom
z = 3 + 4i;                              # sufiks i lub j tworzy liczbę urojoną
abs(z);                                  # 5.0
z.real; z.imag; z.conj(); angle(1i);     # 3.0, 4.0, (3-4i), pi/2
real(z); imag(z); conj(z);               # także jako funkcje (jak w MATLAB)
complex(1, -2); complex("1-2i");         # konstruktor
math.sqrt(-1);                           # 1i  (sqrt i log liczby ujemnej dają complex)
math.exp(1i * math.pi);                  # (-1+1.2246e-16i)
```

Działają `+ - * / ^`, `==`, `hash` (klucze słowników) i adnotacje `x: complex`. Porównania `<`, `>`
zgłaszają `TypeError` (porównuje się `abs(z)`). Macierze zespolone: rozdział 23 ("Macierze zespolone").

### 5.6 Bajty

```axiom
d = b"GET /\r\n\x00\xff";               # literał bajtowy (tylko ASCII i \xHH)
d[0]; d[1:3]; len(d); 0xff in d;         # int 0..255, bytes, długość, test zawartości
t = "zażółć".encode();                   # bytes (UTF-8); także "utf-16", "ascii", "latin-1", "cp1250", "cp1252"
t.decode("utf-8"); t.hex(); bytes.fromhex("de ad"); bytes([65, 66]); bytes(3);
open("plik.bin", "rb").read();           # tryb binarny: read() zwraca bytes, write() przyjmuje bytes
d.xor(b"");                       # XOR z kluczem powtarzanym cyklicznie (rozszerzenie Axiom)
```

---

## 6. Wyrażenia i operatory

Priorytety od najniższego:

| Poziom | Operatory |
|---|---|
| 1 | `lambda`, `=>` |
| 2 | `x if c else y` |
| 3 | `??` (koalescencja none) |
| 4 | `or` |
| 5 | `and` |
| 6 | `not` |
| 7 | `in`, `not in`, `is`, `is not`, `<`, `<=`, `>`, `>=`, `!=`, `==` (łańcuchowe: `0 <= i < n`) |
| 8 | `\|` |
| 9 | `xor` (XOR bitowy) |
| 10 | `&` |
| 11 | `<<`, `>>` |
| 12 | `a to b`, `a to b step k` (zakresy) |
| 13 | `+`, `-` |
| 14 | `*`, `@`, `/`, `//`, `%` |
| 15 | jednoargumentowe `+x`, `-x`, `~x` |
| 16 | `^` potęga (alias `**`), prawostronnie łączna: `2 ^ 3 ^ 2 == 512`, `-2 ^ 2 == -4` |
| 17 | `await x` |
| 18 | `x[i]`, `x.a`, `x?.a`, `f(...)` |

### 6.1 Lambdy

```axiom
kwadrat = lambda x => x * x;                # krótka forma (jedno wyrażenie)
dodaj   = lambda (a: i32, b: i32) -> i32 => a + b;

obsluz = lambda (zdarzenie) {              # pełna forma z blokiem (niemożliwa w Pythonie)
    log(zdarzenie);
    return zdarzenie.id;
};

# zapis jak w C# (bez słowa lambda)
kwadrat = x => x * x;
dodaj   = (a: int, b: int) => a + b;
stala   = () => 42;
obsluz  = e => { log(e); return e.id; };   # po => blok { } jest ciałem lambdy
osoby.where(o => o.wiek >= 18).select(o => o.imie);
```

Forma `x => ...` jest równoważna `lambda x => ...`, z jedną różnicą: po `=>` klamra otwiera blok
instrukcji (jak w C#), a nie słownik. Słownik zwracany z krótkiej lambdy trzeba ująć w nawias:
`x => ({"k": x})`.

### 6.2 Wyrażenia składane

Bez zmian względem Pythona:

```axiom
kwadraty = [x ^ 2 for x in 0 to 9 if x % 2 == 0];
indeks   = {s: i for i, s in enumerate(slowa)};
unikalne = set{w.lower() for w in slowa};
gen      = (x * 2 for x in dane);
```

### 6.3 Wywołania generyczne

`nazwa<T>(args)` (bez spacji przed `<`) jest wywołaniem generycznym, np. `List<int>()`, `maks<f64>(a, b)`.
Porównania zapisuje się ze spacjami (`a < b`), więc `a<b>(c)` zawsze oznacza wywołanie generyczne.

### 6.4 Zakresy

```axiom
for i in 1 to 10 { ... }             # 1, 2, ..., 10 (włącznie z końcem)
for i in (1 to 10) { ... }           # nawias jest opcjonalny
for i in 0 to 100 step 5 { ... }     # 0, 5, ..., 100
for i in 10 to 1 step -1 { ... }     # odliczanie: 10, 9, ..., 1
for i in range(0, n) { ... }         # 0, 1, ..., n-1 (jak w Pythonie: bez końca)
for i in range(0, n, 2) { ... }      # z krokiem
```

`a to b` to zakres **domknięty** (zawiera `b`), jak w Kotlinie czy Pascalu (`for i := 1 to 10`).
`range(a, b)` działa jak w Pythonie i **nie zawiera** `b`, co jest wygodne przy indeksach
(`range(0, len(lista))`). Zakres jest wartością (`r = 1 to 5; r.to_list()`), działa też jako wzorzec
w `match` (`case 1 to 9 => ...`). Operatory `..` i `..=` nie istnieją. Wycinki list zapisuje się
jak w Pythonie: `lista[2:5]`.

**Zakresy zmiennoprzecinkowe** (jak dwukropek w MATLAB `0:0.25:1`): jeśli początek, koniec lub krok
nie jest liczbą całkowitą, wynikiem jest lista `float`. Liczba elementów jest liczona z tolerancją
błędów zaokrągleń, a elementy jako `start + k * krok` (bez kumulacji błędu), więc koniec jest osiągany
dokładnie:

```axiom
0 to 1 step 0.25;          # [0.0, 0.25, 0.5, 0.75, 1.0]
len(0 to 1 step 0.1);      # 11
1.0 to 0 step -0.5;        # [1.0, 0.5, 0.0]
```

`linspace(a, b, n)` i zakresy jako widoki bez materializacji: planowane (typ macierzowy).

---

## 7. Instrukcje sterujące

```axiom
if x < 0 {
    print("ujemna");
} elif x == 0 {
    print("zero");
} else {
    print("dodatnia");
}

while kolejka {
    obsluz(kolejka.pop());
}

for i in range(0, n) {
    if i % 2 == 0 { continue }
    if i > 100 { break }
} else {
    print("pętla zakończona bez break");       # semantyka for-else z Pythona
}

for klucz, wartosc in slownik.items() { ... }

# etykiety pętli — wyjście z zagnieżdżenia
zewn: for i in range(0, n) {
    for j in range(0, m) {
        if siatka[i, j] == cel { break zewn }
    }
}
```

### 7.1 match (dopasowanie wzorców)

```axiom
match polecenie {
    case ["idz", kierunek] => idz(kierunek)
    case ["wez", *przedmioty] if przedmioty => {
        for p in przedmioty { wez(p) }
    }
    case Punkt(x = 0, y = 0) => print("początek układu")
    case int() | float() as liczba => print(liczba)
    case Wynik.Ok(v) => uzyj(v)
    case _ => print("nieznane")
}
```

Pojedyncze wyrażenie po `=>` nie wymaga klamer, a wiele instrukcji wymaga bloku `{ }`.
Po `=>` może też stać pojedyncza instrukcja sterująca: `case _ => raise ValueError(...)`,
`return`, `break`, `continue`, `pass`.
Dla typów `enum` kompilator sprawdza kompletność dopasowania.

### 7.2 with i defer

```axiom
with open("dane.txt") as f, blokada {
    tresc = f.read();
}

fun przetworz() {
    plik = open("log.txt", "w");
    defer plik.close();          # wykona się przy wyjściu z bloku, także przez wyjątek
    ...;
}
```

---

## 8. Funkcje

```axiom
fun(str) powitanie(imie: str, *, glosno: bool = false) {
    tekst = f"Cześć, {imie}!";
    return tekst.upper() if glosno else tekst;
}

fun suma(*liczby, **opcje) { ... }     # *args / **kwargs jak w Pythonie
```

### 8.0 Słowa `fun`, `met`, `con` i typ zwracany

| Deklaracja | Znaczenie |
|---|---|
| `fun nazwa(...) { }` | funkcja (w ciele klasy: funkcja statyczna, bez `this`) |
| `fun(T) nazwa(...) { }` | funkcja zwracająca typ `T` |
| `met nazwa(...) { }` | metoda (tylko w ciele `class`/`struct`/`interface`/`enum`) |
| `met(T) nazwa(...) { }` | metoda zwracająca typ `T` |
| `con(...) { }` | konstruktor (tylko w ciele klasy), bez nazwy i typu zwracanego |

Typ zwracany podaje się **w nawiasie bezpośrednio po słowie kluczowym**. Zapisy `met(i32) Count() { ... }`
i `met Count() { ... }` są równoprawne. Pierwszy dodatkowo deklaruje typ wyniku, który jest sprawdzany
(i w razie potrzeby konwertowany) przy `return`, tak jak typy parametrów. Pythonowy zapis `-> T` po liście
parametrów nie jest dozwolony w deklaracjach (zostaje w typach funkcyjnych `fn(A) -> R` i w lambdach).

```axiom
fun(i32) dodaj(a: i32, b: i32) { return a + b; }
fun(str?) szukaj(d, k) { return d.get(k); }
async fun(bytes) pobierz(url: str) { ... }
```

- Parametry pozycyjne, nazwane, domyślne, `*args`, `**kwargs`, separatory `/` i `*`: jak w Pythonie.
- **Wartości domyślne są obliczane przy każdym wywołaniu** (inaczej niż w Pythonie), więc `fun f(x = [])` jest bezpieczne.
- Funkcja bez `return` zwraca `none`.
- `yield` tworzy generator, a `async fun` korutynę.
- Dekoratory działają jak w Pythonie. Część z nich (`@jit`, `@aot`, `@parallel`, `@cuda`,
  `@inline`, `@export`) to **dyrektywy kompilatora**, a nie zwykłe funkcje.

### 8.1 Przeciążanie i wielokrotna dyspozycja

Funkcje o tej samej nazwie z różnymi sygnaturami typowanymi tworzą zestaw przeciążeń, wybierany
statycznie lub (dla `dyn`) w czasie wykonania, podobnie jak w Julii:

```axiom
fun(f64) pole(k: Kolo) { return PI * k.r ^ 2 }
fun(f64) pole(p: Prostokat) { return p.a * p.b }
```

Zasady (działają w interpreterze, w czasie wykonania):

- Zestaw tworzą funkcje (także `fun`/`met` w ciele klasy) o **tej samej nazwie w tym samym zasięgu**
  i różnych sygnaturach. Definicja o identycznej sygnaturze zastępuje poprzednią (np. w REPL).
- Wywołanie wybiera wariant, do którego pasują liczba, nazwy i typy argumentów. Spośród pasujących
  wygrywa najbardziej szczegółowy: dokładny typ > podklasa (bliższa w hierarchii lepsza) > interfejs
  > konwersja `int → f64` > parametr bez typu; mniej użytych wartości domyślnych jest lepsze.
- Brak pasującego wariantu albo kilka równie dobrych daje `TypeError` z listą dostępnych sygnatur.
- Funkcje z dekoratorami nie tworzą zestawu (dekorator zastępuje nazwę jak w Pythonie).
- Statyczny wybór wariantu przy kompilacji: planowane (etap 2).

### 8.2 Własność: `mut` i `move`

Obiekt może naraz zmieniać jedna funkcja albo czytać wiele. Kontrola działa **przed uruchomieniem** modułu
(także w `axiom check` i w edytorze), a każde naruszenie jest błędem.

| Parametr | Co wolno funkcji |
|---|---|
| `x: T` | czytać obiekt wywołującego (pożyczka do odczytu) |
| `mut x: T` | także go zmieniać: `x.append(...)`, `x[i] = ...`, `x.pole = ...` |
| `move x: T` | przejąć go na własność; zmienna przekazana przez wywołującego przestaje być dostępna |

```axiom
fun(int) suma(xs: List<int>) { return sum(xs); }
fun dodaj(mut xs: List<int>, x: int) { xs.append(x); }
fun zapisz(move xs: List<int>) { ... }

xs = [1, 2];
dodaj(xs, 3);
zapisz(move xs);                   # `move` można pominąć: decyduje parametr
xs = [];                           # nowa wartość — zmienna znów jest dostępna
```

Błędem jest:

- zmiana zwykłego parametru: przypisanie do pola lub elementu, `del`, metoda zmieniająca obiekt (także własnej
  klasy, gdy typ jest znany) albo przekazanie go do parametru `mut`; również przez `y = x` i w lambdzie,
- użycie zmiennej po `move`, także gdy oddano ją tylko w jednej gałęzi albo w poprzednim obiegu pętli,
- oddanie pożyczonego parametru albo zmiennej, której używa funkcja zagnieżdżona,
- przekazanie tego samego obiektu do `mut` i do innego parametru: `f(a, a)`,
- zmiana kolekcji w pętli, która po niej przechodzi (chyba że zaraz potem jest `break` / `return`),
- użycie pliku, gniazda lub bazy po `close()`, pamięci po `ffi.free` oraz `ffi.alloc` bez zwolnienia.

Przypisanie `x = ...` do parametru zmienia tylko zmienną lokalną, więc `mut` nie jest potrzebne:
`fun f(xs) { xs = list(xs); xs.append(1); }`. Liczby, `bool`, `str` i `bytes` są niezmienne, więc `move` niczego
im nie odbiera. `this` i parametry lambd można zmieniać bez oznaczeń. Kopię daje `copy.deepcopy(x)`.

Kontrola śledzi też obiekty schowane w polach, kolekcjach i wynikach funkcji Axiom:

```axiom
fun zle(xs: List<int>) {
    pudla = [xs];
    pudla[0].append(1);            # błąd: zmienia parametr 'xs' (przez 'pudla[0]')
}
```

Nie widzi zmian robionych przez obiekty nieznanego pochodzenia (np. zwrócone z kodu C albo z metody obiektu o nieznanym
typie), a gdy zmienna może wskazywać kilka obiektów, zgłasza błąd tylko wtedy, gdy jest go pewna. Pamięć jest i tak
zwalniana dopiero po zniknięciu ostatniej referencji, więc niewykryty alias nie prowadzi do odczytu zwolnionego obiektu.

### 8.3 Zależności: `needs`

Funkcja, która sięga poza program, deklaruje to w nagłówku, po parametrach (i po `where`):

```axiom
import http, sqlite3;

fun(str) pobierz(url: str) needs net { return http.get(url).text; }
fun zapisz_strone(url: str, baza: str) needs net, db {
    db = sqlite3.connect(baza);
    db.execute("INSERT INTO strony VALUES (?)", (pobierz(url),));
}
```

| Zależność | Czego dotyczy |
|---|---|
| `net` | `socket`, `http` / `requests` |
| `db` | `sqlite3.connect` |
| `fs` | `open`, funkcje plikowe `os`, `os.path`, `shutil`, `glob`, `gzip.open`, `zipfile`, zapis wykresów |
| `proc` | `subprocess`, `os.system` |
| `env` | `os.getenv`, `os.environ`, `os.path.expanduser` |
| `ffi` | funkcje `extern "C"`, `import c`, moduł `ffi` |

- Użycie bez deklaracji, wprost lub przez inną funkcję, to błąd przed uruchomieniem.
- Liczy się **użycie nazwy**, nie tylko wywołanie: `map(pobierz, adresy)` wymaga `needs net`, a funkcja, która
  dostaje inną funkcję w parametrze, nie deklaruje niczego.
- Klauzulę mogą mieć też `met`, `con`, metody interfejsów i właściwości (`prop x: T needs fs { ... }`). Lambda ma
  zależności funkcji, w której powstała.
- Kod poza funkcjami i bloki `test` mogą używać wszystkiego.
- Metodę obiektu o nieznanym typie sprawdza interpreter w chwili wywołania (`NeedsError`).
- Konsola, czas, liczby losowe i karta graficzna nie są śledzone.

`axiom needs plik.ax` wypisuje zależności funkcji, `axiom check --fix plik.ax` dopisuje brakujące `needs` i `mut`,
a `reflect.signature(f).needs` podaje je w programie.

---

## 9. Klasy, struktury, interfejsy

### 9.1 class: obiekt referencyjny, dynamiczny

```axiom
class Zwierze {
    imie: str;                          # pole z typem (opcjonalnie)

    con(imie: str) {
        this.imie = imie;
    }

    met(str) daj_glos() { return "..." }

    met(str) __str__() { return f"{type(this).__name__}({this.imie})" }
}

class Pies(Zwierze) {
    con(imie: str, rasa: str) {
        super().con(imie);              # konstruktor klasy bazowej
        this.rasa = rasa;
    }
    met(str) daj_glos() { return "Hau!" }
    met(str) opis() { return f"{imie}, {rasa}: {daj_glos()}"; }   # pola i metody bez this.

    fun(Pies) kundel(imie: str) { return Pies(imie, "kundel"); }   # statyczna
}

p = Pies.kundel("Burek");
print(p.daj_glos());
```

**`this` działa jak w C#.** Metoda (`met`) i konstruktor (`con`) **nie deklarują** obiektu jako
parametru. Obiekt bieżący jest w nich dostępny automatycznie jako `this`:

- `this` można użyć tylko w `met`/`con` (także w lambdach i funkcjach zagnieżdżonych w metodzie,
  które przechwytują je jak każdą inną zmienną). Poza metodą jest to błąd składni.
- **Jak w C# `this.` można pominąć.** Nazwa, która nie jest zmienną lokalną ani parametrem, jest
  szukana najpierw wśród pól i metod obiektu (także odziedziczonych), a dopiero potem w module.
  Przypisanie `x = ...` trafia do pola, jeśli `x` jest polem zadeklarowanym w klasie albo już
  istniejącym w obiekcie. W przeciwnym razie tworzy zmienną lokalną. Parametr o tej samej nazwie
  co pole przesłania pole, wtedy trzeba napisać `this.x` (typowo w konstruktorze:
  `con(imie) { this.imie = imie; }`).
- `this` nie można przypisać ani zadeklarować jako parametru. Parametr `self` w `met` jest błędem
  z podpowiedzią, by użyć `this`.
- `fun` w ciele klasy to funkcja statyczna: nie dostaje `this` i wywołuje się ją przez klasę
  (`Pies.kundel(...)`) albo przez obiekt.
- Konstruktor klasy bazowej wywołuje się przez `super().con(...)`, a inne metody bazowe przez
  `super().metoda(...)`.

Metody specjalne (`__add__`, `__getitem__`, `__iter__`, `__enter__`...) deklaruje się jako `met`
i działają jak w Pythonie. Dziedziczenie wielokrotne jest dozwolone (MRO C3).

#### Właściwości, pola statyczne i tylko do odczytu

```axiom
class Konto {
    private saldo: f64 = 0;                      # modyfikatory dostępu: patrz 9.4
    static liczba_kont: int = 0;                 # pole statyczne: wspólne dla klasy
    readonly numer: int;                         # przypisanie tylko w konstruktorze
    prop wlasciciel: str { get; set; } = "?";    # właściwość automatyczna (= pole)
    prop id: int { get; private set; }           # odczyt publiczny, zapis tylko w klasie
    prop stan: f64 => saldo;                     # tylko do odczytu, wyrażenie
    prop limit: f64 {                            # pełna: akcesory get i set (wartość: value)
        get { return _limit ?? 100.0; }
        set { if value < 0 { raise ValueError("limit < 0"); } _limit = value; }
    }
    _limit: f64? = none;

    con(numer: int) { this.numer = numer; liczba_kont += 1; id = numer * 10; }
    fun(int) ile() { return liczba_kont; }       # fun widzi pola statyczne bez prefiksu
}

k = Konto(7);
k.limit = 500;          # wywołuje set
print(k.stan, Konto.liczba_kont, Konto.ile());
k.numer = 1;            # AttributeError: pole 'numer' jest tylko do odczytu (readonly)
k.stan = 1;             # AttributeError: właściwość 'stan' jest tylko do odczytu (brak set)
```

- Właściwość wygląda z zewnątrz jak pole; `get`/`set` to metody z niejawnym `this` (w `set` wartość
  przychodzi jako `value`). `prop x: T { get; }` bez `set` daje pole ustawiane tylko w `con`.
- Pole `static` jest atrybutem klasy: `Konto.liczba_kont`, w metodach i funkcjach klasy także bez
  prefiksu (`liczba_kont += 1`). Przypisanie przez obiekt (`k.liczba_kont = 0`) zmienia pole klasy.
- `readonly` można ustawić tylko w konstruktorze (także konstruktorze klasy pochodnej przez `super().con`).

### 9.2 struct: typ wartościowy, o stałym układzie w pamięci

Przeznaczony do kodu wydajnego, SIMD, GPU i FFI. Kopiowany przez wartość, bez dziedziczenia,
pola znane w czasie kompilacji:

```axiom
@layout(c)                          # układ zgodny z C ABI
struct Punkt3 {
    x: f32;
    y: f32;
    z: f32;

    met(f32) dlugosc() { return sqrt(x^2 + y^2 + z^2) }
}

p = Punkt3(1.0, 2.0, 3.0);
```

### 9.2a record: niemutowalny typ danych i wyrażenie `with`

Rekord (jak `record` w C# albo `@dataclass(frozen=True)` w Pythonie) to `struct` z polami `readonly`,
konstruktorem z pól, automatycznym `==`, `hash` i `repr`:

```axiom
record Punkt(x: f64, y: f64 = 0.0);
record Osoba(imie: str, wiek: int) {
    met(str) opis() { return f"{imie} ({wiek})"; }
}
record Para<K, V>(klucz: K, wartosc: V);

p = Punkt(1.0, 2.0);
q = p with { y = 5.0 };          # kopia z podmienionymi polami; p się nie zmienia
p.x = 3.0;                       # AttributeError: pole 'x' jest tylko do odczytu
```

`obiekt with { pole = wartość, ... }` działa też dla zwykłych klas i struktur (płytka kopia; można w ten
sposób ustawić pola `readonly`) oraz dla słowników (`d with { klucz = 1 }` — klucze jako tekst).
Nieznane pole to `AttributeError`.

### 9.2b Metody rozszerzające

Jak w C#, metodę można dopisać do istniejącego typu — także wbudowanego — bez dziedziczenia:

```axiom
fun str.krzycz(n: int = 1) { return this.upper() + "!" * n; }
fun(int) list.suma_kwadratow() { return sum([x * x for x in this]); }
fun Punkt.dlugosc() { return (x ^ 2 + y ^ 2) ^ 0.5; }   # niejawne this.x, this.y jak w metodzie

"hej".krzycz();            # "HEJ!"
[1, 2, 3].suma_kwadratow();  # 14
```

Metody własne typu mają pierwszeństwo przed rozszerzeniami (`fun str.upper()` nie zmienia `"x".upper()`).
Rozszerzenie klasy działa też dla jej podklas. Rozszerzenie jest widoczne od chwili wykonania definicji
(w całym programie, także w innych modułach).

### 9.2c Atrybuty i refleksja

Atrybut (jak w C#) to klasa pochodna wbudowanej `Attribute`. Zapisany jak dekorator przed klasą, metodą,
funkcją, polem albo właściwością nie zmienia celu — zostaje do niego dołączony jako metadane:

```axiom
class Tabela(Attribute) { con(nazwa: str) { this.nazwa = nazwa; } }
class Wymagane(Attribute) { }
class Dlugosc(Attribute) { con(maks: int) { this.maks = maks; } }

@Tabela("osoby")
class Osoba {
    @Wymagane @Dlugosc(50)
    imie: str;
    wiek: int = 18;
    met(str) opis(prefix: str = "-") { return prefix + imie; }
}

import reflect;
reflect.get_attribute(Osoba, Tabela).nazwa;              # "osoby" (atrybuty klas są dziedziczone)
reflect.get_attribute(Osoba, Dlugosc, "imie").maks;      # 50 — atrybut pola
for p in reflect.fields(Osoba) { print(p.name, p.type, p.default, p.attributes); }
reflect.signature(Osoba.opis).text;                      # "opis(prefix: str = '-') -> str"
```

Moduł `reflect`: `fields(typ | obiekt)` → krotki `(name, type, readonly, default, has_default, attributes, owner)`
(także pola klas bazowych), `methods(typ, special = false)`, `signature(f)` → `(name, params, returns, is_async,
is_method, type_params, text)`, gdzie `params` to krotki `(name, type, default, has_default, kind)`,
`attributes(x, typ = none, member = none)`, `get_attribute`, `has_attribute`, `type_args(obiekt)` (np.
`{"T": int}` dla `Box<int>`), `mro(typ)` (nazwy klas), `is_method(f)`. Do dynamicznego dostępu służą też
`getattr`, `setattr`, `hasattr`, `dir`, `vars`, `type`, `isinstance`.

### 9.3 interface: kontrakt strukturalny

```axiom
interface Ksztalt {
    met(f64) pole();
    met(f64) obwod();
}
```

Typ spełnia interfejs, jeśli ma wymagane metody. Jawna deklaracja nie jest potrzebna (typowanie
strukturalne, jak `Protocol` w Pythonie): `isinstance(x, Ksztalt)` i adnotacje (`List<Ksztalt>`) sprawdzają
obecność metod abstrakcyjnych (bez treści).

Metody interfejsu z treścią są **implementacją domyślną** — dostaje ją klasa, która jawnie dziedziczy po
interfejsie (`class Kwadrat(Ksztalt)`). Takiej klasy nie można utworzyć, dopóki nie implementuje wszystkich
metod abstrakcyjnych (także z interfejsów bazowych): `TypeError: ... brak implementacji metod abstrakcyjnych`.

### 9.4 Widoczność

Domyślnie wszystko w module jest publiczne (jak w Pythonie). Nazwy zaczynające się od `_` są
prywatne dla modułu (konwencja). Słowo `pub` jest wymagane tylko w eksportach ABI (`@export`).

Składowe klasy (pola, metody, funkcje, właściwości) mogą mieć modyfikatory dostępu jak w C#:

| Modyfikator | Dostęp |
|---|---|
| `public` (domyślny) | wszędzie |
| `protected` | w klasie i w klasach pochodnych |
| `private` | tylko w klasie, w której składową zadeklarowano (także w jej lambdach i funkcjach zagnieżdżonych) |

```axiom
class Konto {
    private saldo: f64 = 0;
    protected historia: List<str>;
    private met sprawdz() { ... }
    prop id: int { get; private set; }       # osobny poziom dostępu dla set
}
k.saldo;            # AttributeError: 'saldo' jest prywatne (private) w klasie Konto
```

W interpreterze dostęp jest sprawdzany w czasie wykonania (`AttributeError`). Sprawdzanie w czasie
kompilacji: planowane.

---

## 10. Wyjątki

```axiom
try {
    wynik = 10 / dzielnik;
} except ZeroDivisionError as e {
    log(e);
    wynik = 0;
} except (ValueError, TypeError) {
    raise;
} else {
    print("bez błędów");
} finally {
    sprzatnij();
}

raise ValueError("zła wartość") from przyczyna;
```

Grupy wyjątków (np. z zapytań równoległych i `spawn`) obsługuje `except*`, jak w Pythonie 3.11:

```axiom
try { wyniki = dane.par().select(przetworz).to_list() }
except* ValueError as grupa { log(grupa.exceptions) }
```

Hierarchia wyjątków jest zgodna z Pythonem (`BaseException → Exception → ...`). W kodzie
kompilowanym (`@jit`/`@aot`) wyjątki są implementowane bez kosztu na ścieżce bez błędu
(zero-cost unwinding w LLVM). Błąd w kernelu `@cuda` wraca jako wyjątek przy `await` (patrz 15.3).

---

## 11. Moduły i pakiety

```axiom
import math;
import numerika.linalg as la;
from kolekcje import Kolejka, Stos;
from . import narzedzia;            # import względny
```

- Plik `.ax` jest modułem, a katalog z `module.ax` jest pakietem (odpowiednik `__init__.py`).
- Kod najwyższego poziomu wykonuje się raz, przy pierwszym imporcie.
- Punkt wejścia programu:

```axiom
fun(i32) main(args: list[str]) {
    print("Witaj, Axiom!");
    return 0;
}
```

Jeśli plik nie definiuje `main`, wykonywany jest kod najwyższego poziomu (tryb skryptowy).

- Moduły są szukane w katalogu bieżącego pliku, w katalogu skryptu, w `src/` projektu, w pakietach
  projektu, w `lib/` obok interpretera i w katalogach ze zmiennej `AXIOM_PATH` (oddzielonych `;`).

### 11.1 Projekty i pakiety (`axiom.toml`)

```toml
[package]
name = "aplikacja"
version = "0.1.0"
main = "src/main.ax"          # uruchamiany przez `axiom run`
# lib = "src/lib.ax"          # plik wejściowy, gdy projekt jest używany jako pakiet

[dependencies]
narzedzia = { path = "../narzedzia" }
kolory = { git = "https://github.com/uzytkownik/kolory-ax", tag = "v1.0" }   # także branch = / rev =

[dev-dependencies]
asercje = { path = "../asercje" }
```

| Polecenie | Działanie |
|---|---|
| `axiom new NAZWA` / `axiom init` | nowy projekt: `axiom.toml`, `src/main.ax`, `tests/test_main.ax`, `.gitignore` |
| `axiom add NAZWA --path KAT` / `--git URL [--tag T \| --branch B \| --rev R] [--dev]` | dopisuje zależność (komentarze w pliku zostają) i instaluje |
| `axiom remove NAZWA` | usuwa zależność |
| `axiom install` | pobiera zależności (także przechodnie) do `.axiom/pakiety/`, zapisuje `axiom.lock` z commitami |
| `axiom update [NAZWA...]` | jak `install`, ale ignoruje zapisane commity (pobiera najnowsze wersje) |
| `axiom deps` | lista zainstalowanych pakietów |
| `axiom run` / `axiom test` | w katalogu projektu: `[package].main` / testy z `tests/` |

`import narzedzia` ładuje plik wejściowy pakietu (`lib`, albo pierwszy istniejący z `src/lib.ax`,
`src/narzedzia.ax`, `src/module.ax`, `narzedzia.ax`, `module.ax`), a `import narzedzia.tekst` —
`src/tekst.ax` pakietu. `axiom.lock` warto dodać do repozytorium: `axiom install` odtworzy z niego
dokładnie te same wersje. Zależności z gita wymagają programu `git`. Centralny rejestr pakietów
(`kolory = "1.0"`) jest **planowany**.

---

## 12. Tryby wykonania: interpreter, JIT, AOT

> **Stan:** program wykonuje interpreter (maszyna rejestrowa, a dla części konstrukcji drzewo składni). Funkcje `@jit` / `@aot` / `@parallel` z typowanego
> podzbioru (bool, int, float, `Matrix`, `List<f64>`, `List<int>`) są tłumaczone na C++ i kompilowane
> kompilatorem systemowym (MSVC `cl` / `c++`) do biblioteki w `.axcache/`; reszta działa w interpreterze
> (`jit_status(f)` podaje powód). `axiom build plik.ax` tworzy samodzielny plik wykonywalny (interpreter +
> skompilowane moduły), `axiom build --lib` — moduł `.axc`. Planowane: JIT na LLVM.

Docelowo:

| Tryb | Polecenie | Zachowanie |
|---|---|---|
| Interpreter | `axiom run plik.ax` | Natychmiastowe wykonanie (bytecode na maszynie wirtualnej) |
| JIT | domyślnie włączony | Kompilacja „gorących” funkcji i funkcji `@jit` przez LLVM ORC |
| AOT | `axiom build plik.ax` | Kompilacja do pliku wykonywalnego lub biblioteki (`.so`/`.dll`) |

```axiom
@jit
fun(f32) calculate(x: f32, y: f32) {
    return x * y + 10.0;
}

@jit                                     # bez typów: specjalizacja przy pierwszym wywołaniu
fun norma(v) {                           # dla każdej kombinacji typów argumentów
    s = 0.0;
    for x in v { s += x * x }
    return sqrt(s);
}
```

- Pierwsze wywołanie funkcji `@jit` generuje kod maszynowy, a kolejne korzystają z wersji skompilowanej.
- Dla funkcji dynamicznych kompilator tworzy **wersje wyspecjalizowane** pod kombinacje typów argumentów,
  ze strażnikami typów i powrotem do interpretera (deoptymalizacja) przy niezgodności.
- Skompilowany kod jest buforowany na dysku (`.axcache/`) między uruchomieniami.
- `@jit(strict = true)` zgłasza błąd kompilacji, jeśli funkcji nie da się w pełni otypować
  (gwarancja braku narzutu dynamicznego).

---

## 13. Współbieżność: task, parallel, async

> **Stan:** `spawn` / `async` / `await` działają na planiście zadań (lekkie włókna przełączane w punktach
> oczekiwania: `await`, `join`, `zadania.sleep`, operacje na kanałach, gniazdach i blokadach). Dostępne są
> `Channel`, `Mutex`, `RwLock`, `Semaphore`, `Event`, `Barrier`, `Atomic`, `gather`, moduł `zadania`
> (`sleep`, `yield_now`, `wait_any`, `wait_for`, `timeout`...). Kod interpretowany działa na jednym wątku
> systemowym; wiele rdzeni wykorzystują `parallel for` i `@parallel` w funkcjach `@jit`. `.par()`
> w zapytaniach zachowuje semantykę kolejności, ale w interpreterze liczy sekwencyjnie.

Trzy poziomy, jeden harmonogram (work-stealing scheduler).

### 13.1 Zadania (task)

```axiom
t = spawn oblicz(dane);        # uruchamia lekkie zadanie i zwraca Task<T>
wynik = await t;               # czeka na wynik (w kodzie async)
wynik = t.join();              # czeka blokująco (w kodzie synchronicznym)
```

### 13.2 async / await

```axiom
async fun(bytes) pobierz(url: str) {
    odp = await http.get(url);
    return await odp.body();
}

async fun main() {
    wyniki = await gather([pobierz(u) for u in adresy]);   # gather: Task<List<T>>
}
```

W przeciwieństwie do Pythona korutyny Axiom działają na **wielu rdzeniach** (nie ma GIL).

### 13.3 Równoległość danych (parallel)

```axiom
@parallel                               # funkcja elementowa, automatycznie wektoryzowana i
fun(f32) podwoj(x: f32) {             # rozkładana na rdzenie przy wywołaniu na tensorze
    return x * 2;
}
y = podwoj(dane);                        # dane: tensor<f32, N>

parallel for i in range(0, n) {                # pętla równoległa; iteracje muszą być niezależne
    wynik[i] = f(wejscie[i]);
}

parallel for i in range(0, n) reduce(+: suma) {
    suma += dane[i];
}
```

Kompilator analizuje zależności w `parallel for`. Wykryty zapis do współdzielonej zmiennej poza
`reduce` lub typem atomowym jest błędem kompilacji.

### 13.4 Synchronizacja

`Mutex<T>`, `RwLock<T>`, `Atomic<T>`, `Channel<T>`, `Barrier`, `Semaphore`. Dane chronione muteksem są
dostępne wyłącznie przez blok `with`:

```axiom
licznik = Mutex(0);
with licznik as c { c.value += 1 }
```

---

## 14. Zapytania (LINQ): filtrowanie i transformacje

Axiom ma wbudowany, **natywnie kompilowany** język zapytań wzorowany na C# LINQ. Działa na każdym
źródle iterowalnym (`list`, `dict`, `set`, generator, tensor, plik, kanał...) w dwóch równoważnych
formach:

- **składnia zapytań** (*query syntax*): `from ... where ... select ...`,
- **składnia metod** (*method syntax*): `.where(...).select(...)`.

Obie formy mają **wariant jednowątkowy** (domyślny) i **wielowątkowy** (`parallel from` / `.par()`),
który jest odpowiednikiem PLINQ.

### 14.1 Przykład

```axiom
dorosli = from o in osoby
          where o.wiek >= 18
          orderby o.nazwisko, o.imie
          select f"{o.imie} {o.nazwisko}";

# to samo w składni metod
dorosli = osoby
    .where(lambda o => o.wiek >= 18)
    .order_by(lambda o => o.nazwisko)
    .then_by(lambda o => o.imie)
    .select(lambda o => f"{o.imie} {o.nazwisko}");

# to samo z placeholderem `_` (patrz 14.5)
dorosli = osoby.where(_.wiek >= 18).order_by(_.nazwisko).then_by(_.imie).select(f"{_.imie} {_.nazwisko}");
```

### 14.2 Składnia zapytań: klauzule

Zapytanie zaczyna się od `from` i kończy klauzulą `select` lub `group ... by ...`. Między nimi
może wystąpić dowolna liczba klauzul pośrednich, w dowolnej kolejności:

| Klauzula | Znaczenie | Odpowiednik metody |
|---|---|---|
| `from x in zrodlo` | zmienna zakresu; kolejne `from` = iloczyn kartezjański / spłaszczenie | `select_many` |
| `from x: T in zrodlo` | jw. z jawnym typem elementu (rzutowanie/filtrowanie typu) | `of_type<T>()` |
| `where warunek` | filtrowanie | `where` |
| `let nazwa = wyr` | zmienna pomocnicza widoczna w dalszych klauzulach | `select` (wewnętrznie) |
| `join y in zr2 on klucz1 equals klucz2` | złączenie wewnętrzne (hash join) | `join` |
| `join y in zr2 on k1 equals k2 into g` | złączenie grupowe (pozwala na left join) | `group_join` |
| `orderby k1 [asc\|desc], k2 [asc\|desc]` | sortowanie stabilne, wielokluczowe | `order_by` / `then_by` |
| `distinct [by klucz]` | usunięcie duplikatów (rozszerzenie względem C#) | `distinct` / `distinct_by` |
| `skip n`, `take n` | stronicowanie (rozszerzenie względem C#) | `skip`, `take` |
| `skip while w`, `take while w` | jw. warunkowo | `skip_while`, `take_while` |
| `select wyr` | projekcja, **kończy zapytanie** | `select` |
| `group wyr by klucz` | grupowanie, **kończy zapytanie** | `group_by` |
| `... into nazwa` | kontynuacja: wynik `select`/`group` staje się nowym źródłem | — |

Słowa `where`, `select`, `orderby`, `join`, `on`, `equals`, `into`, `group`, `let`, `asc`, `desc`,
`take`, `skip`, `distinct` są **kontekstowe**. Są słowami kluczowymi tylko wewnątrz zapytania,
więc poza nim można ich używać jako nazw (np. funkcja `select()` z modułu `io`).

**Odróżnienie od importu.** Na początku instrukcji `from a.b import c` jest importem, a `from x in ...`
zapytaniem. Parser rozstrzyga to, patrząc dwa tokeny w przód (`in` albo `:` po identyfikatorze).

**Łamanie linii.** Zapytanie można dowolnie rozpisać na wiele linii, bo nowa linia nic nie znaczy.
Nawiasy ani `\` nie są potrzebne. Instrukcja z zapytaniem kończy się średnikiem po `select`
lub `group ... by` (albo po kontynuacji `into`).

#### Przykłady

```axiom
# złączenie + projekcja do krotki nazwanej
raport = from z in zamowienia
         join k in klienci on z.klient_id equals k.id
         where z.kwota > 1000
         orderby z.kwota desc
         select (klient = k.nazwa, kwota = z.kwota);

# left join (złączenie grupowe)
wszyscy = from k in klienci
          join z in zamowienia on k.id equals z.klient_id into zam
          select (k.nazwa, liczba = zam.count(), suma = zam.sum(_.kwota));

# grupowanie z kontynuacją
top_miasta = from o in osoby
             group o by o.miasto into g
             let srednia = g.average(_.wiek)
             where g.count() >= 10
             orderby srednia desc
             take 5
             select (miasto = g.key, srednia);

# kilka źródeł (iloczyn kartezjański z filtrem)
pary = from a in 1 to 20
       from b in a to 20
       let c = math.isqrt(a*a + b*b)
       where c <= 20 and c*c == a*a + b*b
       select (a, b, c);
```

**Rekordy anonimowe.** Projekcja często tworzy krotki nazwane `(nazwa = wyr, ...)`, odpowiednik
`new { ... }` z C#. Element bez nazwy, będący dostępem do pola (`k.nazwa`) lub zmienną, otrzymuje
nazwę tego pola lub zmiennej. Typ rekordu jest wyznaczany statycznie, a pola są dostępne przez `.`.

### 14.3 Składnia metod: operatory

Każde źródło iterowalne ma te metody (zdefiniowane w interfejsie `Queryable<T>`, implementowanym
automatycznie przez wszystko, co ma `__iter__`).

| Grupa | Operatory |
|---|---|
| Filtrowanie | `where(p)`, `of_type<T>()`, `distinct()`, `distinct_by(k)`, `take(n)`, `skip(n)`, `take_while(p)`, `skip_while(p)`, `take_last(n)`, `skip_last(n)` |
| Projekcja | `select(f)`, `select_many(f)`, `enumerate()`, `zip(inne)`, `chunk(n)`, `window(n)`, `flatten()` |
| Sortowanie | `order_by(k)`, `order_by_desc(k)`, `then_by(k)`, `then_by_desc(k)`, `reverse()` |
| Grupowanie i złączenia | `group_by(k, [wartosc])`, `join(inne, k1, k2, wynik)`, `group_join(...)`, `left_join(...)`, `to_lookup(k)` |
| Zbiory | `union(b)`, `intersect(b)`, `difference(b)`, `concat(b)` (+ wersje `_by(k)`) |
| Kwantyfikatory | `any([p])`, `all(p)`, `contains(x)` |
| Element | `first([p])`, `first_or(dom, [p])`, `last(...)`, `single(...)`, `element_at(i)` |
| Agregacja | `count([p])`, `sum([f])`, `min([f])`, `max([f])`, `min_by(k)`, `max_by(k)`, `average([f])`, `aggregate(ziarno, f, [polacz])` |
| Materializacja | `to_list()`, `to_set()`, `to_dict(k, [v])`, `to_tensor<T>()`, `to_array()` |
| Wykonanie | `for_each(f)`, `par(...)`, `seq()`, `ordered()`, `unordered()`, `with_cancel(token)` |

Składnia zapytań jest tłumaczona przez kompilator na wywołania tych metod (jak w C#), więc obie formy
mają identyczną semantykę i wydajność i można je mieszać:

```axiom
n = (from o in osoby where o.aktywny select o).count();
```

### 14.4 Wariant wielowątkowy (PLINQ)

```axiom
# składnia zapytań
wynik = parallel from p in pomiary
        where p.jakosc > 0.9
        select przelicz(p);

# składnia metod
wynik = pomiary.par().where(_.jakosc > 0.9).select(przelicz);

# z opcjami
wynik = parallel(threads = 8, ordered = true, chunk = 4096) from p in pomiary
        where p.jakosc > 0.9
        select przelicz(p);
```

| Opcja | Domyślnie | Znaczenie |
|---|---|---|
| `threads` | liczba rdzeni | maksymalny stopień równoległości |
| `ordered` | `false` | zachowanie kolejności elementów źródła w wyniku |
| `chunk` | automatycznie | rozmiar paczki przy partycjonowaniu |
| `merge` | `"auto"` | `"buffered"`, `"streaming"`, `"full"`: sposób łączenia wyników wątków |
| `device` | `cpu` | `gpu` dla źródeł tensorowych (patrz 14.7) |

Semantyka wariantu równoległego:

- **Kolejność.** Bez `ordered` kolejność wyniku jest nieokreślona. `orderby` w zapytaniu zawsze daje
  wynik posortowany (sortowanie równoległe, stabilne). Operatory zależne od pozycji (`take`, `skip`,
  `first`, `zip`, `enumerate`) w trybie `unordered` dają błąd kompilacji (w kodzie typowanym) albo
  wyjątek `QueryOrderError` (w kodzie dynamicznym). Trzeba wtedy użyć `ordered`.
- **Partycjonowanie.** Dla źródeł z dostępem swobodnym (`list`, tensor, zakres) stosowane są zakresy
  indeksów z kradzieżą pracy (work stealing). Dla zwykłych iteratorów stosowane jest pobieranie paczkami.
  Wszystko działa na tym samym schedulerze co `spawn` i `parallel for` (rozdział 13).
- **Agregacje** (`sum`, `count`, `min`, `max`, `average`, `aggregate`, `group_by`, `to_dict`) liczone są
  lokalnie w każdym wątku i łączone na końcu. `aggregate` w trybie równoległym wymaga funkcji łączącej
  `polacz` (np. `aggregate(0, lambda acc, x => acc + x, lambda a, b => a + b)`).
- **Czystość lambd.** Lambdy w zapytaniu równoległym nie mogą modyfikować przechwyconych zmiennych
  (kompilator zgłasza błąd, tak jak w `parallel for`). Dozwolone są `Atomic<T>`, `Mutex<T>` i `Channel<T>`.
- **Wyjątki.** Pierwszy wyjątek przerywa pozostałe wątki. Wszystkie zgłoszone wyjątki są zbierane
  w `ExceptionGroup`, którą obsługuje się przez `except*` albo `except ExceptionGroup`.
- **Anulowanie:** `.with_cancel(token)` lub `parallel(cancel = token)`.
- **Powrót do trybu sekwencyjnego:** `.seq()` (np. żeby wykonać efekt uboczny po stronie jednego wątku).

```axiom
wyniki = pliki.par()
    .select(wczytaj_i_parsuj)            # równolegle
    .where(_.poprawny)                   # równolegle
    .seq()                               # dalej jeden wątek
    .for_each(lambda r => db.zapisz(r));
```

### 14.5 Placeholder `_`

Wewnątrz argumentu wywołania metody zapytania wyrażenie zawierające `_` jest skrótem jednoargumentowej
lambdy. Każde wystąpienie `_` w tym argumencie oznacza ten sam parametr:

```axiom
osoby.where(_.wiek >= 18);          # == where(lambda o => o.wiek >= 18)
liczby.select(_ * _);               # == select(lambda x => x * x)
osoby.order_by(_.nazwisko.lower());
```

Zasięg placeholdera to najbliższy otaczający argument wywołania. Dla lambd wieloargumentowych lub
zagnieżdżonych trzeba użyć jawnego `lambda`.

### 14.6 Wykonanie natywne: leniwość i fuzja

> **Stan:** leniwość działa w interpreterze; fuzja, inline lambd, SIMD i optymalizacje kompilatora
> są **planowane** (etap 3).

- **Leniwość.** Zapytanie zwraca obiekt `Query<T>` (iterowalny), a nic nie jest liczone przed
  iteracją lub materializacją (`to_list`, `count`, `first`, `for ... in`...). Każda iteracja wykonuje
  zapytanie od nowa. `.cache()` zapamiętuje wynik.
- **Fuzja.** W kodzie kompilowanym (JIT/AOT) cały łańcuch `where/select/take/sum...` jest łączony w
  **jedną pętlę** bez obiektów pośrednich, iteratorów i alokacji lambd. Lambdy są wstawiane inline.
  Na przykład:

  ```axiom
  s = dane.where(_ > 0).select(_ * 2.0).sum()
  ```

  kompiluje się do odpowiednika:

  ```axiom
  s = 0.0
  for x in dane { if x > 0 { s += x * 2.0 } }
  ```

  a dla `dane: tensor<f32, ?>` dodatkowo do pętli wektoryzowanej SIMD (maska zamiast skoku).
- **Specjalizacja typów.** `Query<T>` jest generyczne, więc w kodzie typowanym znany jest dokładny typ
  elementów na każdym etapie, a błędy (np. `select(_.nzwisko)`) są wykrywane w czasie kompilacji.
- **Kod dynamiczny.** W interpreterze zapytanie działa jako łańcuch leniwych iteratorów. JIT fuzjuje
  je po rozpoznaniu typów w czasie wykonania.
- **Optymalizacje** wykonywane przez kompilator: przenoszenie `where` przed `select`/`join`, gdy to
  możliwe, `order_by(...).take(n)` jako częściowe sortowanie (top-k na kopcu), `join` jako hash join
  budowany na mniejszym źródle, `count()` na źródle z rozmiarem bez iteracji.

### 14.7 Zapytania na tensorach i GPU

> **Stan:** planowane (etap 5); `parallel(device = gpu)` zgłasza `NotImplementedError`.

Dla źródeł tensorowych zapytania są tłumaczone na operacje kolumnowe, a z `device = gpu` na kernele
(lambdy muszą wtedy spełniać ograniczenia `@cuda`, patrz 15.5):

```axiom
t: tensor<f32, ?> = czujnik.odczyty();

y = parallel(device = gpu) from x in t
    where x > prog
    select x * skala;               # wynik: tensor<f32, ?> pozostający na GPU

srednia = y.average();              # redukcja również na GPU
```

`where` daje kompakcję strumienia (prefix-sum + scatter), `select` operację elementową, a agregaty
redukcję drzewiastą.

### 14.8 Zapytania asynchroniczne

> **Stan:** `Channel` działa (także `for x in kanal`); zapytania asynchroniczne i `async for` po strumieniu
> są planowane (`async for` jest dziś przyjmowane i działa jak zwykłe `for`).

Dla źródeł asynchronicznych (`AsyncIterable`, `Channel`) wynikiem jest `AsyncQuery[T]`:

```axiom
async fun monitoruj(zdarzenia: Channel[Zdarzenie]) {
    alarmy = from z in zdarzenia
             where z.poziom >= Poziom.Blad
             select z.opis;
    async for a in alarmy { powiadom(a) }
}
```

---

## 15. GPU / CUDA

> **Stan:** działają kernele `@cuda` na kartach NVIDIA, `buffer<T>`, tensory (16), `cuda.launch`, `gpu.*`, strumienie,
> wiele kart i wyjątki z karty. Planowane: `struct` i `vec<T, N>` w kernelach, akceleratory innych firm.

**Funkcja `@cuda` nigdy nie liczy się na CPU.** Bez karty, sterownika albo kompilatora NVRTC (CUDA Toolkit)
`buffer<T>(...)` i `cuda.launch(...)(...)` zgłaszają `CudaError`. Wywołanie kernela jak zwykłej funkcji to `TypeError`.
Program, który ma działać także bez karty, sprawdza `cuda.is_available()` i sam wybiera inną funkcję.

### 15.1 Kernele

```axiom
@cuda
fun dodaj_wektory(A: buffer<f32>, B: buffer<f32>, mut C: buffer<f32>, n: i32) {
    i = gpu.global_id(0);
    if i < n {
        C[i] = A[i] + B[i];
    }
}
```

Kernel wykonuje się w `grid × block` wątkach. Wymiar `d` to literał 0, 1 lub 2 (domyślnie 0):

| Funkcja | Znaczenie |
|---|---|
| `gpu.global_id(d)`, `gpu.local_id(d)`, `gpu.block_id(d)` | numer wątku w całości, numer w bloku, numer bloku |
| `gpu.block_size(d)`, `gpu.grid_size(d)` | wątki w bloku, bloki |
| `gpu.sync_threads()` | czeka na wszystkie wątki bloku |
| `gpu.shared<T, N>()` | tablica wspólna dla wątków bloku; `N` to literał lub stała modułu |
| `gpu.atomic_add(b, i, v)`, `gpu.atomic_min`, `gpu.atomic_max` | niepodzielna zmiana `b[i]`, zwraca poprzednią wartość |

Zwykły zapis `b[i] += v` z wielu wątków do tego samego elementu gubi zmiany, tak jak w CUDA C++.

### 15.2 Bufory i uruchamianie

```axiom
A = buffer<f32>([1.0, 2.0, 3.0]);       # kopia listy (także Matrix, bytes) na kartę
C = buffer<f32>(1000);                  # 1000 zer
C.write(dane); C.to_list(); C.to_matrix(10, 100); C[0]; len(C); C.dtype; C.free();

async fun main() {
    cpu_task = spawn calculate(dane);
    gpu_task = cuda.launch(dodaj_wektory, grid = (n + 255) // 256, block = 256)(A, B, C, n);

    await cpu_task;
    await gpu_task;                     # CPU nie jest blokowane w czasie pracy GPU
}
```

- `grid` (liczba bloków) i `block` (wątki w bloku, domyślnie 256) to liczba albo krotka do 3 liczb.
- Pamięć bufora jest zwalniana razem z ostatnią referencją albo przez `free()`. Odczyt `C[0]` w pętli jest wolny,
  bo każdy raz kopiuje dane z karty; lepiej raz wywołać `to_list()`.
- Zwolniona pamięć jest zachowywana do ponownego użycia (do 1 GB na kartę); `free()` oddaje ją od razu.
- `cuda.memory()` zwraca `(wolne, wszystkie)` bajty karty, a `cuda.source(kernel)` wygenerowane źródło CUDA C++.

### 15.3 Kolejność i błędy

`cuda.launch(...)(...)` zwraca `Task`. Kernele jednego strumienia wykonują się w kolejności uruchomienia, więc następny
kernel widzi wyniki poprzedniego także bez `await`. Bez `stream =` wszystkie trafiają do głównego strumienia karty.

```axiom
s = cuda.stream();                                          # albo cuda.stream(device = 1)
t = cuda.launch(dlugi, grid = 64, stream = s)(A);           # liczy niezależnie od głównego strumienia
with s { cuda.launch(k, grid = 4)(B); C = D * 2; }          # w bloku: kernele i działania na tensorach w s
s.wait(inny);                                               # dalsze kernele w s czekają na to, co jest teraz w `inny`
s.done(); s.synchronize();                                  # czy skończył; czekaj na koniec
```

Kernele z różnych strumieni, które używają tego samego bufora (i choć jeden go zmienia), same na siebie czekają w
kolejności uruchomienia. Strumienie niczego więc nie psują, a przyspieszają tylko pracę na osobnych danych.

Błąd w kernelu kończy jego wątek i wraca jako wyjątek z numerem wątku: `IndexError` (indeks poza buforem),
`ZeroDivisionError`, `OverflowError` (np. wartość poza `i32`), `AssertionError` albo typ z `raise Typ("tekst")`.
Zgłasza go `await`, a bez `await` odczyt lub zapis bufora, który zależy od tego kernela, albo `cuda.synchronize()`. Pozostałe wątki kończą pracę, więc bufory mogą
zawierać część wyników. `try` wewnątrz kernela nie działa.

### 15.4 Wiele kart

```axiom
a = buffer<f32>(dane, device = 1);        # albo device = "gpu:1"; tak samo tensor.zeros(8, device = "gpu:1")
b = a.to(0);                              # kopia na karcie 0
await cuda.launch(k, grid = 4)(a);        # działa na karcie, na której są dane
cuda.set_device(1);                       # karta domyślna (`gpu` bez numeru)
```

Karta kernela wynika kolejno z `stream`, `device`, danych i karty domyślnej. Dane na innej karcie zgłaszają `CudaError`,
nic nie jest kopiowane samo. Dostępne są `cuda.device_count()`, `cuda.device_name(i)`, `cuda.memory(i)`,
`cuda.current_device()` i `cuda.synchronize(i)` (bez numeru: wszystkie karty).

Zmienna środowiskowa `AXIOM_CUDA_VIRTUAL=2` udaje dwie karty na jednej: mają osobną pamięć i strumienie, więc program dla
wielu kart można sprawdzić na laptopie. Szybciej od tego nie działa.

### 15.5 Ograniczenia kodu `@cuda`

- Każdy parametr ma typ: liczba, `bool`, `buffer<T>` (`T`: `f32`, `f64`, `i32`, `i64`, `u8`) albo `tensor<T, ?, ?>`
  (1–4 wymiary; `m[i, j]`, `m.shape[0]`, `len(m)`). Parametr `buffer<T>` przyjmuje też tensor bez przerw w pamięci. Kernel niczego nie
  zwraca, a dane, które zmienia, oznacza `mut`. Nagłówek jest sprawdzany przed uruchomieniem programu, a treść
  przy pierwszym `cuda.launch`.
- W środku działa to, co w `@jit`: liczby, pętle, warunki, funkcje matematyczne i wywołania innych funkcji
  z typami. Nie działają teksty, listy, macierze, obiekty, `parallel for` i rekurencja.
- `@device` oznacza funkcję pomocniczą tylko dla kerneli. Zwykłe funkcje można wywoływać bez oznaczenia.
- Zmienne modułu (liczby, `bool`) są przekazywane przy uruchomieniu, tylko do odczytu.
- Działania na `f32` i literale albo liczbie całkowitej dają `f32`, a z `f64` dają `f64`. Zmienna `s = 0.0` jest `f64`;
  do szybkich sum na zwykłych kartach napisz `s: f32 = 0.0`.
- `+ - * /` zaokrąglają tak samo jak na CPU. Funkcje takie jak `sin` mogą się różnić na ostatnich cyfrach.
- `@cuda(fast = true)` włącza szybszą, mniej dokładną matematykę. `@cuda(check = false)` wyłącza kontrolę
  indeksów: zapis poza bufor psuje wtedy dane albo przerywa pracę karty.

Ścieżka kompilacji: AST → CUDA C++ → NVRTC → kod karty (`.axcache/axcuda_*.cubin`) → CUDA Driver API. Zmienna
środowiskowa `AXIOM_CUDA=0` wyłącza CUDA, a `CUDA_VISIBLE_DEVICES` wybiera kartę.

---

## 16. Tensory i bufory

> **Stan:** tensory działają na CPU i na kartach NVIDIA. Planowane: DLPack, sprawdzanie kształtów przed uruchomieniem,
> algebra liniowa inna niż mnożenie (rozkłady ma `Matrix`, rozdział 23).

```axiom
a: tensor<f32, 1024, 1024> = tensor.zeros();
b = tensor.rand<f32>(1024, 1024);
c = a @ b;                                # mnożenie macierzowe
d = c[0:10, :];                           # wycinek (widok, bez kopiowania)
e = c.T + 1.0;                            # rozszerzanie kształtu jak w NumPy
f = d.to(gpu);                            # kopia na karcie; dalsze działania na f liczy karta
print(f.sum(), f.max(axis = 0).to_list());
```

- **Tworzenie:** `tensor([[1, 2], [3, 4]])`, `tensor.zeros`, `ones`, `full`, `empty`, `eye`, `arange`, `linspace`, `rand`,
  `randn`, `from_buffer`; opcje `dtype = "f32"` (albo `<f32>`) i `device = gpu`. `tensor.seed(n)` ustala liczby losowe,
  takie same na CPU i karcie.
- **Typy elementów:** `f64` (domyślny dla liczb z kropką), `f32`, `i64`, `i32`, `u8`, `bool`; do 8 wymiarów. Wynik działania ma
  szerszy z typów, a zwykła liczba nie poszerza `f32`. Wynik spoza zakresu `i32` i `u8` to `OverflowError`, `i64` się zawija.
- **Działania:** `+ - * / // % ^ @`, porównania (dają maskę `bool`), `& | xor ~`, `abs`, `sqrt`, `exp`, `log`, `sin`…, `clip`,
  `tensor.where`, `maximum`, `minimum`, `concat`, `stack`, `allclose`.
- **Redukcje:** `sum`, `prod`, `mean`, `var`, `std`, `min`, `max`, `argmin`, `argmax`, `any`, `all` z `axis =` i `keepdims =`.
- **Kształt i dane:** `shape`, `ndim`, `size`, `dtype`, `device`, `T`, `reshape`, `transpose`, `flatten`, `squeeze`, `unsqueeze`,
  `astype`, `copy`, `to(cpu)`, `to(gpu)`, `item`, `to_list`, `to_matrix`, `buffer`.
- **Widoki:** wycinek, `T` i `reshape` (gdy się da) dzielą dane z oryginałem, więc `t[0, :] = 5` zmienia `t`. `a += b` tworzy nowy tensor.
- **Kształt w typie:** `tensor<f32, 3, ?>` (`?`: dowolny) jest sprawdzany w czasie wykonania, przy przypisaniu i przekazaniu
  argumentu. Deklaracja bez wartości daje zera.
- **Urządzenia:** działanie na tensorach z różnych urządzeń to `ValueError`; nic nie jest przenoszone ani liczone zastępczo na CPU.
  Działania na karcie wracają od razu, a odczyt wyniku czeka na kartę. Maska `t[t > 0]` na karcie nie działa (jest `tensor.where`).
- **Kod natywny:** `tensor<T, ?, ?>` może być parametrem funkcji `@jit` i kernela `@cuda` (1–4 wymiary), a funkcja `@parallel`
  przyjmuje tensor na CPU.

---

## 17. FFI — biblioteki natywne

> **Stan:** działają `extern "C" from "biblioteka"`, `import c "nagłówek.h"` i moduł `ffi` (`alloc`, `read`,
> `write`, `string`). Planowane: `@export` (biblioteki dla C), FFI do C++ / C#, most do Pythona (etap 6).

### 17.1 Deklaracje extern

```axiom
extern "C" from "libm" {
    fun(f64) cos(x: f64);
    fun(f64) sin(x: f64);
}

extern "C" from "mylib.dll" {
    @layout(c) struct Obraz { szer: i32; wys: i32; dane: ptr<u8> }
    fun(i32) przetworz_obraz(img: ptr<Obraz>);
}

wynik = cos(0.5);
```

### 17.2 Import nagłówków C (generowanie automatyczne)

```axiom
import c "opencv2/core.h" as cv;          # bindingi generowane przez libclang
```

### 17.3 Kod niebezpieczny

Operacje na `ptr<T>`, ręczna alokacja i rzutowania wskaźników są dozwolone tylko w bloku
`unsafe { ... }` lub w funkcji `unsafe fun`.

### 17.4 Eksport

```axiom
@export("C")
pub fun(i32) axiom_suma(a: i32, b: i32) { return a + b }
```

`axiom build --lib` tworzy bibliotekę z nagłówkiem `.h` gotowym do użycia w C/C++.

### 17.5 Most do Pythona

`import py "numpy" as np` udostępnia moduły CPython przez osadzony interpreter, z zerokopiowym
przekazywaniem tablic (DLPack, buffer protocol). To ułatwia stopniową migrację.

---

## 18. Model pamięci

> **Stan:** w interpreterze obiekty są zliczane referencjami **bez** wykrywania cykli
> (cykl referencji nie jest zwalniany). Wykrywanie cykli i ostrzeżenia o `spawn`: planowane.

- **Obiekty `class`, `list`, `dict`...:** pamięć zarządzana, czyli zliczanie referencji z wykrywaniem cykli
  (deterministyczne niszczenie, `__del__` i `defer` działają przewidywalnie).
- **`struct` i skalary:** typy wartościowe, na stosie lub w rejestrach.
- **Tensory i bufory:** jawny właściciel, widoki bez kopiowania, zwalnianie przy utracie ostatniej
  referencji. `buf.release()` wymusza wcześniejsze zwolnienie (np. pamięci GPU).
- **Brak GIL:** współbieżny dostęp do obiektów mutowalnych z wielu zadań musi być synchronizowany.
  Kompilator ostrzega o przekazaniu mutowalnego obiektu do `spawn` bez `Mutex`/`Channel`/kopii.

---

## 19. Architektura implementacji

```
Kod źródłowy (.ax)
   │
   ▼
Lexer  (tokeny; nowa linia = biały znak)
   │
Parser (rekurencyjny zstępujący, Pratt dla wyrażeń; bloki = { }, ; = koniec instrukcji)
   │
AST → analiza nazw/zasięgów → inferencja typów
   │
   ├──► Bytecode → VM (interpreter)
   │
   └──► Axiom IR (dialekt MLIR)
            ├──► LLVM IR → LLVM ORC (JIT) / obiekt natywny (AOT)  ── CPU, SIMD
            └──► dialekty gpu/nvvm → PTX                          ── NVIDIA GPU
                                       (w przyszłości: backend ADEX)
Runtime (C++): scheduler zadań, GC/RC, alokatory urządzeń, FFI, DLPack
```

Implementacja kompilatora w C++.

**Uwaga o lekserze.** Dzięki klamrom i średnikom lekser nie generuje tokenów INDENT/DEDENT ani
NEWLINE i nie śledzi stosu wcięć. Nowa linia jest zwykłym białym znakiem, a granice instrukcji
wyznaczają wyłącznie `;` i `}`.

---

## 20. Różnice względem Pythona — ściąga

| Python | Axiom |
|---|---|
| Bloki przez wcięcie i `:` | Bloki przez `{ }`, bez `:` po nagłówku |
| Koniec linii kończy instrukcję | Instrukcję kończy `;` (jak w C#), nowa linia nic nie znaczy |
| `def f(x) -> int:` | `fun(int) f(x) { }` (typ zwracany w nawiasie, opcjonalny) |
| `def m(self, x):` w klasie | `met m(x) { }`, obiekt jako niejawne `this` |
| `def __init__(self, ...):` | `con(...) { }` |
| `self.x` | `this.x` |
| `super().__init__(...)` | `super().con(...)` |
| `@staticmethod def f():` | `fun f() { }` w ciele klasy |
| `pass` dla pustego bloku | `{ }` (`pass` opcjonalne) |
| Zasięg funkcyjny | Zasięg blokowy (jak w C++) |
| `\` do łamania linii | Niepotrzebny: instrukcja trwa do `;` (3.4) |
| `{}` = pusty słownik | `{:}` = pusty słownik, `set{}` = pusty zbiór |
| Docstring `"""..."""` | Komentarz `##` |
| `True/False/None` | `true/false/none` (stare formy jako aliasy) |
| `lambda x: x*2` | `lambda x => x*2`, plus lambdy wieloliniowe z blokiem |
| `range(a, b)` | `range(a, b)` bez zmian, plus zakres domknięty `a to b` (`step k`) |
| `x ** 2` | `x ^ 2` (`**` pozostaje aliasem) |
| `a ^ b` (XOR) | `a xor b` |
| Domyślne argumenty obliczane raz | Domyślne argumenty obliczane przy każdym wywołaniu |
| GIL | Brak GIL, prawdziwa równoległość |
| Typy tylko jako podpowiedzi | Typy sprawdzane i używane do kompilacji |
| List comprehension, `filter`/`map` | Plus natywne zapytania LINQ: `from ... where ... select`, `.where().select()`, wariant równoległy `parallel from` / `.par()` |
| — | `struct`, `enum` algebraiczne, `interface`, `defer`, `match` jako wyrażenie, `spawn`, `parallel for`, `@cuda`, `extern`, `unsafe` |
| `@property` | `prop x: T { get { } set { } }` |
| `_x` (konwencja) | `private x` / `protected x` (sprawdzane) |
| `1j` | `1i` lub `1j` |
| `unittest` | bloki `test "nazwa" { }` + `axiom test` |

Narzędzie `axiom migrate plik.py` (22.3) automatycznie konwertuje kod Pythona: zamienia wcięcia na
klamry, dopisuje średniki, `def` na `fun`/`met`/`con` (z typem zwracanym z `-> T`), `self` na `this`
(także w f-stringach), `None`/`True`/`False` na małe litery, `lambda x:` na `lambda x =>`, `{}` na `{:}`,
`a ^ b` na `a xor b`, docstringi na komentarze `##`, `@staticmethod` na `fun` i zgłasza miejsca do
ręcznej poprawki (np. moduły Pythona bez odpowiednika, `match`/`case`, `@classmethod`, `yield`).

---

## 21. Plan rozwoju

| Etap | Zakres |
|---|---|
| 1. **Axiom Core** | Lekser, parser (klamry), zmienne, funkcje, klasy, typy, moduły, wyjątki, zapytania LINQ (jednowątkowe, leniwe iteratory), interpreter bytecode |
| 2. **Native Compiler** | Generowanie LLVM IR, kompilacja AOT, FFI, wykorzystanie bibliotek C/C++ |
| 3. **JIT Engine** | Kompilacja gorących funkcji, specjalizacja typów, deoptymalizacja, cache kodu, fuzja zapytań do pojedynczych pętli SIMD |
| 4. **Parallel Runtime** | Pula wątków, scheduler zadań, async/await, `parallel for`, zapytania równoległe (`parallel from` / `.par()`), synchronizacja |
| 5. **GPU Runtime** | CUDA, pamięć urządzeń, kernele, strumienie, operacje asynchroniczne, zapytania tensorowe na GPU |
| 6. **Ecosystem** | `axpm`, profiler, biblioteki numeryczne, most do Pythona, backend ADEX (gotowe już w etapie 1: LSP, debugger DAP, `axfmt`, `axdoc`, `migrate`, `axiom test`) |

---

## 22. Testy i narzędzia

### 22.1 Bloki testów

```axiom
fun(int) dodaj(a: int, b: int) { return a + b; }

test "dodawanie" {
    assert(dodaj(2, 2) == 4);
}
test "wyjątek przy złym typie" {
    try { dodaj("a", 1); assert(false, "brak wyjątku"); } except TypeError { }
}
```

Bloki `test "nazwa" { ... }` są pomijane przy zwykłym uruchomieniu. `axiom test [plik|katalog...]`
wykonuje kod modułów, a potem każdy blok osobno (wyjątek = test niezaliczony) i wypisuje podsumowanie.
Opcje: `--filter tekst` (tylko testy zawierające tekst w nazwie), `--junit raport.xml` (raport dla CI).
Kod wyjścia jest różny od zera, gdy któryś test się nie powiódł.

**Testy własności** mają listę danych, które `axiom test` losuje według typów:

```axiom
test "odwrócenie dwa razy nic nie zmienia" (xs: List<int>) {
    assert(list(reversed(list(reversed(xs)))) == xs);
}
test "dzielenie" (a: int, b: int in 1 to 100) where a > b { assert(a // b >= 1); }
```

- Dane: liczby, `bool`, `str`, `bytes`, `List`, `Set`, `Dict`, `Tuple`, `T?`, unie, enumy, struktury i klasy (przez
  typy parametrów konstruktora). `nazwa in zbiór` losuje z zakresu lub kolekcji i może używać wcześniejszych danych.
- `where` odrzuca dane; gdy przechodzi mniej niż 1 na 20, test kończy się błędem.
- Każdy test wykonuje się 100 razy (`--trials N`). Ziarno jest stałe, więc przebieg jest powtarzalny; inne dane daje
  `--seed N` albo `--seed random` (wypisuje użyte ziarno).
- Po błędzie dane są upraszczane, a raport podaje najprostszy znaleziony przykład i polecenie do powtórzenia.
- Liczby zmiennoprzecinkowe nie obejmują `nan` ani nieskończoności.

### 22.2 Polecenia

| Polecenie | Działanie |
|---|---|
| `axiom plik.ax`, `axiom run plik.ax` | uruchomienie skryptu |
| `axiom` | konsola interaktywna: historia (`~/.axiom_history`), strzałki, Tab, `%time wyrażenie` |
| `axiom check [--fix] ścieżki` | składnia, własność (8.2) i zależności (8.3) bez uruchamiania; `--fix` dopisuje `mut` i `needs` |
| `axiom needs ścieżki` | zależności funkcji: sieć, baza, pliki... |
| `axiom test [ścieżki]` | testy (22.1) |
| `axiom fmt [--check] pliki` | formatter `axfmt`: wcięcia 4 spacje według `{ }`, kontynuacje instrukcji, puste linie |
| `axiom doc plik.ax [-o wynik]` | `axdoc`: dokumentacja Markdown z komentarzy `##` |
| `axiom migrate plik.py [-o wynik.ax]` | konwersja z Pythona z raportem miejsc do poprawy (20) |
| `axiom migrate plik.m [-o wynik.ax]` | konwersja z MATLAB-a / Octave z raportem miejsc do poprawy (23.1) |
| `axiom lsp` | serwer języka (LSP) dla edytorów |
| `axiom dap` | debugger (Debug Adapter Protocol) dla edytorów |
| `--lang=pl` / `AXIOM_LANG=pl` | komunikaty po polsku (domyślnie są po angielsku) |

### 22.3 VS Code

Rozszerzenie `tools/vscode-axiom` (instalacja: `tools/install-vscode.ps1`) daje podświetlanie,
fragmenty kodu, błędy na bieżąco, podpowiedzi, podgląd dokumentacji, przejdź do definicji, znajdź
użycia, zmianę nazwy, formatowanie, debugowanie (punkty przerwania, także warunkowe, krokowanie,
zmienne, konsola debugowania) oraz polecenia uruchamiania pliku, testów i konsoli.

---

### Linter

`axiom lint [--fix] [--ignore L003,L006] <plik.ax|katalog...>` zgłasza typowe błędy w formacie
`plik:linia:kolumna: KOD opis` (kod wyjścia 1, gdy są ostrzeżenia):

| Kod | Ostrzeżenie | `--fix` |
|---|---|---|
| L001 | nieużywany import | usuwa instrukcję stojącą samodzielnie w linii |
| L002 | `x == none` / `x != none` | zamienia na `is none` / `is not none` |
| L003 | porównanie z `true` / `false` przez `==` / `!=` | — |
| L004 | kod nieosiągalny po `return` / `raise` / `break` / `continue` | — |
| L005 | zmienna lokalna funkcji przypisana, ale nieużywana (nazwy z `_` są pomijane) | — |
| L006 | zmienna przesłania funkcję lub typ wbudowany (`list`, `str`, `len`...) | — |
| L007 | `except` bez typu z samym `pass` | — |
| L008 | powtórzony klucz w literale słownika | — |
| L009 | przypisanie zmiennej do samej siebie | — |

### Pokrycie kodu

`axiom test --coverage [ścieżki]` po testach wypisuje dla każdego mierzonego pliku liczbę linii z instrukcjami,
liczbę wykonanych linii, procent i numery linii niewykonanych. `--lcov raport.info` dodatkowo zapisuje raport
w formacie LCOV (Codecov, Coveralls, rozszerzenia VS Code). Pliki `test_*.ax` i biblioteka standardowa
(`lib/` obok interpretera, chyba że testowana jest ona sama) nie są mierzone.

### Profiler

`axiom prof [--top N] [--sort total|self|calls] plik.ax [arg...]` uruchamia program i po jego zakończeniu
wypisuje (na stderr) tabelę funkcji: liczbę wywołań, czas całkowity (z wywołaniami zagnieżdżonymi; przy
rekurencji liczony raz), czas własny i jego udział w całości oraz średni czas wywołania.

## 23. Obliczenia macierzowe i wykresy

Decyzje projektowe (z planu rozwoju): **indeksy od 0** (jak w Pythonie i C#), literał macierzy
`mat[...]` ze średnikiem jako separatorem wierszy, **`*` to mnożenie macierzowe** (jak w MATLAB),
a `.*` `./` `.^` działają element po elemencie. `@` pozostaje aliasem mnożenia macierzowego.

```axiom
A = mat[1, 2, 3;
        4, 5, 6];                  # Matrix 2x3 (f64)
A[0, 1];  A[-1, -1];               # 2.0, 6.0 (pojedynczy element: float)
A[:, 1];  A[0, :];  A[0:2, 1:3];   # kolumna, wiersz, podmacierz
A[A > 3];                          # maska logiczna -> wektor kolumnowy
A[A > 3] = 0;  A[:, 2] = mat[7; 8];  # przypisania do fragmentów
A.T;  A * A.T;  A .* A;  A ./ 2;  A .^ 2;  A + mat[10; 20];   # broadcasting jak w NumPy/Octave
A.sum();  A.sum(axis = 0);  A.mean(axis = 1);  A.max();  A.cumsum();
x = solve(mat[4, -2; 1, 1], mat[2; 3]);   # układ równań (LU); nadokreślony: lstsq (QR)
x = mat[4, -2; 1, 1] \ mat[2; 3];         # to samo zapisem MATLAB-a (mldivide)
A';  A[end, :];  A[0, end - 1];        # transpozycja; `end` = ostatni indeks w danym wymiarze
det(M); inv(M); rank(M); trace(M); norm(v); eig(S); M ^ 3; M ^ -1;
y = sin(linspace(0, 3.14, 100));    # funkcje elementowe także bez math.
```

- Tworzenie: `zeros`, `ones`, `eye`, `full`, `rand`, `randn`, `randi`, `rand_seed`, `linspace`, `logspace`,
  `diag`, `meshgrid`, `hstack`, `vstack`, `repmat`, `kron`, `mat(lista_list)`.
- Redukcje z parametrem `axis` (0 = kolumny, 1 = wiersze, brak = wszystkie elementy): `sum`, `prod`, `mean`,
  `median`, `min`, `max`, `std`, `var`, `argmax`, `argmin`, `any`, `all`, `cumsum`.
- Kształt: `shape`, `rows`, `cols`, `size`, `reshape(r, c)`, `flatten()`, `to_list()`, `sort(axis)`, `map(f)`.
- Kształt (cd.): `squeeze`, `flip`, `fliplr`, `flipud`, `rot90`, `circshift`, `tril`, `triu`, `diff`, `unique`.
- Algebra liniowa: `solve`, `lstsq`, `mldivide` (`A \ b`), `inv`, `pinv`, `det`, `rank`, `trace`, `norm`, `cond`,
  `null`, `orth`, `dot`, `cross`, `kron`, `expm`, `logm`, `sqrtm`; rozkłady `lu`, `qr`, `chol`, `svd`, `svdvals`,
  `eig` (symetryczne), `eigvals` (ogólne, wynik zespolony).
- Wielomiany i interpolacja: `polyfit`, `polyval`, `roots`, `poly`, `polyder`, `polyint`, `conv`, `deconv`,
  `interp1`, `interp2`, `spline`, `pchip`.
- Całkowanie i różniczkowanie: `trapz`, `cumtrapz`, `integral`, `integral2`, `quad`, `derivative`, `gradient`.
- Równania różniczkowe: `ode45`, `ode23`, `rk4` — `t, y = ode45(f, (t0, t1), y0)`.
- Optymalizacja: `fzero`, `fminbnd`, `fminsearch`.
- Sygnały: `fft`, `ifft`, `fftfreq`, `fftshift`, `lfilter`, `filter_signal`, `xcorr`, okna `hann`, `hamming`, `blackman`.
- Statystyka: `normpdf/cdf/inv`, `tpdf/tcdf`, `chi2pdf/cdf`, `fcdf`, `exppdf/cdf`, `unifpdf/cdf`, `binopdf/cdf`,
  `poisspdf/cdf`, `ttest`, `ttest2`, `chi2test`, `linregress`, `corrcoef`, `cov`, `prctile`, `quantile`, `mode`;
  funkcje specjalne `erf`, `erfc`, `gamma`, `gammaln`, `gammainc`, `beta`, `betainc`.
- Pliki: `readmatrix`, `writematrix` (tekst/CSV), `load_npy`, `save_npy` (format NumPy).
- `find`.
- Porównania dają maskę logiczną (`mat[true, false]`); `if A == B` jest prawdziwe, gdy wszystkie elementy są
  równe (jak w MATLAB). Wektor (1×n lub n×1) w pętli `for` daje liczby, macierz 2D — kolejne wiersze.
- `A'` to transpozycja sprzężona, jak `'` w MATLAB-ie (`A.H`; dla macierzy rzeczywistej to samo co `A.T`; apostrof
  bez spacji tuż po nazwie, `)` lub `]`; `f'..'`, `b'..'`, `r'..'` pozostają
  literałami tekstowymi). `end` wewnątrz `[...]` oznacza ostatni indeks (od 0, więc `rozmiar - 1`) w danym
  wymiarze; uwaga: `v[1:end]` pomija ostatni element (koniec wycinka nie wchodzi) — pełny ogon to `v[1:]`.
- **Macierze zespolone:** `mat[1 + 2i, 3; -1i, 4]`, `complex(A, B)`, `A + 1i * B`, przypisanie `A[0, 1] = 5i`
  (zmienia macierz w zespoloną). Działają: `+ - .* ./ .^`, `*` (macierzowe i przez skalar), `A ^ n` (n całkowite
  >= 0), `/` przez skalar, `==` / `!=`, `-A`, `A.T` (bez sprzężenia), `A'` / `A.H` (sprzężona), indeksowanie
  i wycinki, pętla `for`, `to_list()`, `reshape`, `flatten`, `copy`, redukcje `sum` / `prod` / `mean` (z `axis`),
  `real`, `imag`, `conj`, `abs`, `angle`, `fft` / `ifft`. Gdy żadna część urojona nie jest niezerowa, wynik staje się
  macierzą rzeczywistą (jak w MATLAB-ie). Pozostałe funkcje (np. `inv`, `sin`, `max`, `sort`, `<`) zgłaszają
  `TypeError` zamiast po cichu gubić części urojone; `A / B` dla dwóch macierzy zespolonych — `NotImplementedError`.
- Planowane: algebra liniowa i funkcje elementowe dla macierzy zespolonych, macierze całkowite, tablice n-wymiarowe, widoki bez kopiowania, macierze rzadkie,
  BLAS/LAPACK i wielowątkowość operacji macierzowych.

### 23.1 Tabela MATLAB / Octave → Axiom

| MATLAB / Octave | Axiom |
|---|---|
| `A = [1 2 3; 4 5 6]` | `A = mat[1, 2, 3; 4, 5, 6];` |
| `A(1, 2)` (od 1) | `A[0, 1]` (od 0) |
| `A(end, :)` | `A[end, :]` albo `A[-1, :]` |
| `A(:, 2)` | `A[:, 1]` |
| `A(2:3, :)` | `A[1:3, :]` (koniec wycinka nie wchodzi) |
| `A'`, `A.'` | `A'` albo `A.T` |
| `A * B`, `A .* B`, `A ./ B`, `A .^ 2` | bez zmian |
| `A \ b` | `A \ b` albo `solve(A, b)` |
| `0:0.25:1` | `0 to 1 step 0.25` (lista) albo `linspace(0, 1, 5)` (macierz) |
| `zeros(2,3)`, `ones(n)`, `eye(3)`, `rand(2)` | bez zmian |
| `sum(A)` (kolumny) | `A.sum(axis = 0)` |
| `size(A)`, `numel(A)` | `size(A)` / `A.shape`, `numel(A)` / `A.size` |
| `find(A > 0)` | `find(A > 0)` (indeksy liniowe od 0) |
| `disp(A)`, `fprintf` | `print(A)`, `print(f"{x:.3f}")` |
| `function y = f(x) ... end` | `fun f(x) { ... return y; }` |
| `for i = 1:n ... end` | `for i in 1 to n { ... }` |
| `x = 3 + 4i` | bez zmian |
| `plot(x, y, 'r--')` | `import wykres as plt; plt.plot(x, y, "r--");` |
| `f = @(t) t.^2`, `g = @sin` | `f = (t) => t.^2;`, `g = sin;` |
| `[m, i] = max(v)` (`i` od 1) | `(m, i) = (max(v), argmax(v) + 1);` albo `argmax(v)` (od 0) |
| `[r, c] = size(A)` | `(r, c) = size(A);` |

**Konwerter `axiom migrate plik.m [-o wynik.ax]`** tłumaczy skrypty i funkcje MATLAB-a / Octave według tej
tabeli: bloki `function` / `if` / `for` / `while` / `switch` / `try`, literały macierzy, operatory,
indeksy (od 1 → od 0, z `end`), uchwyty funkcji i funkcje anonimowe (dalsze `f(x)` zostaje wywołaniem),
`[m, i] = max(v)` / `min`. Zmienne używane jako indeksy zachowują wartości z MATLAB-a (pętla
`for k = 1:n` zostaje `1 to n`, a `v(k)` staje się `v[k - 1]`), dlatego indeks z `max` / `min` dostaje
`+ 1`. Funkcje lokalne z końca skryptu trafiają na początek pliku (w Axiom definicja musi poprzedzać
wywołanie). Miejsc niejednoznacznych (np. `[s, k] = sort(v)` — brak `argsort`, struktury, `cellfun`,
`persistent`) konwerter nie zgaduje: wypisuje je w raporcie i na początku pliku wynikowego.

### 23.2 Wykresy

```axiom
import wykres as plt;                   # także: import pyplot as plt
x = linspace(0, 6.28, 200);
plt.subplot(1, 2, 1);
plt.plot(x, sin(x), "b-", label = "sin");
plt.plot(x, cos(x), "r--", label = "cos");
plt.title("Funkcje"); plt.xlabel("x"); plt.legend(); plt.grid();
plt.subplot(1, 2, 2);
plt.hist(randn(1, 1000), bins = 20);
plt.savefig("wykres.svg");             # albo .html; plt.show() otwiera w przeglądarce
```

Formaty linii jak w MATLAB (`"r--o"`: kolor `r g b k m c y`, linia `- -- : -.`, znacznik `o s ^ x + .`).
Wykresy powstają jako SVG bez zewnętrznych bibliotek.

Dostępne: `plot`, `scatter`, `bar`, `hist`, `errorbar(x, y, yerr, "o-", capsize = 4)`,
`fill_between(x, y1, y2, alpha = 0.3)`, `imshow(M, cmap = "viridis" | "gray" | "hot" | "jet" | "coolwarm", vmin, vmax)`,
`colorbar()`, `text(x, y, "napis")`, `axis("equal" | "off" | "auto" | [x0, x1, y0, y1])`, `title`, `xlabel`, `ylabel`,
`suptitle`, `legend`, `grid`, `xlim`, `ylim`, `figure(width, height)`, `subplot`, `clf`, `savefig`, `svg()`, `show()`.

Poziomice: `contour(Z)`, `contour(X, Y, Z)` (X, Y — wektory albo siatki z `meshgrid`), `contour(Z, n)` (n poziomów
równomiernie między min i max), `contour(Z, levels = [...])`, `cmap = ...` albo `colors = "k"`; zwraca listę poziomów.
Wiersze Z to kolejne wartości y, kolumny — kolejne x (jak w MATLAB-ie).

Skala logarytmiczna: `xscale("log")`, `yscale("log")` (`"linear"` przywraca), `semilogx`, `semilogy`, `loglog` (jak
`plot`, z odpowiednią skalą). Podziałka na potęgach 10 z kreskami pośrednimi; wartości <= 0 nie są rysowane.

Planowane: wykresy 3D (`surf`, `mesh`), `contourf`, interaktywne okno z powiększaniem, eksport PNG/PDF, animacje.

---

## 24. Biblioteka standardowa

| Moduł | Zawartość |
|---|---|
| `math` | funkcje i stałe (także dla `complex` i macierzy) |
| `json` | `loads`, `dumps(indent, sort_keys, ensure_ascii, default)`, `load`, `dump` (obiekty `struct`/`class` jako słowniki pól) |
| `re` | `search`, `match`, `fullmatch`, `findall`, `finditer`, `sub` (także z funkcją), `subn`, `split`, `escape`, `compile`, flagi `I M S X`, grupy nazwane `(?P<nazwa>...)` |
| `datetime` | `datetime`, `date`, `timedelta`: arytmetyka, porównania, `strftime` (także po polsku: `lang = "pl"`, `%i` = miesiąc w dopełniaczu), `strptime`, `fromisoformat`, `now`, `today`; strefy czasowe: `timezone(timedelta, nazwa)`, `timezone.utc` / `UTC`, `tzinfo =`, `astimezone`, `utcoffset`, `tzname`, `fold`, `%z` / `%Z` |
| `zoneinfo` | `ZoneInfo("Europe/Warsaw")` (baza IANA), `available_timezones()` |
| `os`, `os.path` | pliki i katalogi, zmienne środowiskowe, `walk`, `system`, `cpu_count`; `join`, `exists`, `splitext`, `getsize`... |
| `shutil`, `glob` | kopiowanie, przenoszenie, `rmtree`, `which`; wzorce `*`, `?`, `[..]`, `**` |
| `subprocess` | `run(polecenie, cwd, check, capture_output)` → `returncode`, `stdout`, `stderr` |
| `base64`, `hashlib`, `uuid` | kodowanie, `md5`/`sha1`/`sha256` (`hexdigest`, `update`), `uuid4()` |
| `statistics` | `mean`, `median`, `mode`, `stdev`, `variance`, `quantiles`, `correlation`, `covariance`, `linear_regression` |
| `csv` | `reader`, `DictReader` (z pliku, tekstu albo listy linii), `format`, `writerows` |
| `itertools`, `functools` | `product`, `permutations`, `combinations`, `chain`, `accumulate`, `groupby`, `pairwise`...; `reduce`, `partial`, `cache` |
| `wykres` (`pyplot`) | wykresy (23.2) |
| `time`, `random`, `sys` | jak w Pythonie (podstawowe funkcje; `time.strftime`, `localtime`, `time_ns`; `sys.executable`) |
| `secrets`, `hmac` | `token_bytes`, `token_hex`, `token_urlsafe`, `randbelow`, `choice`, `compare_digest`; `hmac.digest/hexdigest` (SHA-256) |
| `struct` | `pack`, `unpack`, `calcsize` (formaty jak w Pythonie: `<>!=@`, `bBhHiIqQfd?s`) |
| `toml` (`tomllib`), `xml`, `pickle` | `loads/load/dumps/dump`; `xml.fromstring/parse/tostring(indent)`, `Element`, `SubElement`, `find/findall/iter`; serializacja obiektów Axiom |
| `zlib`, `gzip`, `zipfile` | `compress`, `decompress`, `crc32`, `adler32`; `gzip.open`; `ZipFile(plik, tryb, compression)` z `namelist`, `read`, `writestr`, `write`, `extractall` |
| `socket` | `socket(AF_INET, SOCK_STREAM \| SOCK_DGRAM)`: `bind`, `listen`, `accept`, `connect`, `send/sendall`, `recv`, `sendto/recvfrom`, `settimeout`; `create_connection` |
| `http` (`requests`, `urllib`) | klient `get/post/put/delete/head/patch/request(url, params, json, data, headers, timeout)` → `status`, `text`, `json()`, `headers`; `download`; serwer `serve(port, funkcja_obsługi, host, max_requests)`; `quote`, `unquote`, `urlencode`, `parse_qs` |
| `sqlite3` (`sqlite`) | `connect(plik \| ":memory:", timeout, isolation_level)` → `execute(sql, [..] \| {..})`, `executemany`, `executescript`, `cursor`, `commit`, `rollback`, `close`, `in_transaction`, `with db { }`; kursor: `fetchone`, `fetchall`, `fetchmany`, `for`, `rowcount`, `lastrowid`, `description`; wyjątki `Error`, `OperationalError`, `IntegrityError`, `ProgrammingError` |
| `websocket` (w Axiom) | klient `connect("ws://host:port/ścieżka", timeout, headers)` i serwer `serve(port, obsługa, host, max_connections)`; `send(str \| bytes)`, `recv()` (`none` po zamknięciu), `for m in ws`, `ping`, `close(code, reason)`, `with`; `path`, `headers`, `close_code`; wyjątki `WebSocketError`, `ConnectionClosed` (bez `wss://`) |
| `zadania` | planista zadań: `sleep`, `yield_now`, `spawn`, `gather`, `wait_any`, `wait_for`, `timeout`, `current`, `run` (13) |
| `copy` | `copy`, `deepcopy` |
| `collections` (w Axiom) | `deque`, `Counter`, `defaultdict`, `OrderedDict`, `namedtuple` |
| `heapq`, `bisect` (w Axiom) | `heappush`, `heappop`, `heapify`, `nsmallest`, `nlargest`; `bisect_left/right`, `insort` |
| `argparse`, `logging` (w Axiom) | `ArgumentParser` (`add_argument`, typy, `store_true`, domyślne, pomoc); `getLogger`, `basicConfig(level, format, filename)`, poziomy |
| `pathlib`, `tempfile` (w Axiom) | `Path` (`/`, `name`, `suffix`, `stem`, `parent`, `exists`, `read_text`, `write_text`, `mkdir`, `iterdir`, `glob`); `TemporaryDirectory`, `NamedTemporaryFile`, `mkdtemp` |
| `tarfile` (w Axiom) | `open(plik, "r" \| "r:gz" \| "w" \| "w:gz" \| "a")`, `add` (katalogi rekurencyjnie), `addfile_bytes`, `getnames`, `getmembers`, `extractfile`, `extractall` (z ochroną przed `../`), `is_tarfile` |
| `obserwator` (w Axiom) | `Obserwator(katalog, wzorzec, rekurencyjnie).zmiany()` → `[(rodzaj, ścieżka)]`; `obserwuj(katalog, funkcja, interwal)` |
| `fnmatch` | `fnmatch`, `fnmatchcase`, `filter` |
| `yaml` (w Axiom) | `safe_load`, `safe_load_all`, `dump(sort_keys)`, `dump_all` — mapowania, listy, zapis `[..]`/`{..}`, bloki `\|` i `>`, komentarze, `---` (bez kotwic i znaczników `!!`) |
| `decimal` (w Axiom) | `Decimal` (dowolna precyzja, `quantize`, `normalize`, `sqrt`, tryby `ROUND_*`), `getcontext().prec` |
| `textwrap`, `string`, `fractions`, `configparser` (w Axiom) | `wrap`, `fill`, `dedent`, `indent`; stałe znakowe i `Template`; `Fraction`; pliki INI |
| `kolekcje` (w Axiom) | `Kolejka`, `Stos`, `Licznik` |

Moduły „w Axiom” leżą w katalogu `lib/` jako zwykły kod źródłowy.
Wyrażenia regularne korzystają ze składni ECMAScript (`std::regex`): `\w`, `\d` dotyczą znaków ASCII.
Klient HTTPS korzysta z WinHTTP (Windows); na Linux/macOS działa tylko `http://`.
Operacje sieciowe współpracują z planistą zadań: serwer i klient mogą działać w jednym programie.

```axiom
import http;
fun obsluga(req) {
    if req.path == "/api" { return {"ok": true, "q": req.query}; }   # słownik -> JSON
    return (404, "nie ma: " + req.path);                               # (status, treść)
}
srv = spawn http.serve(8080, obsluga, max_requests = 1);
print(http.get("http://127.0.0.1:8080/api?x=1").json());
await srv;
```

**sqlite3** działa jak w Pythonie: parametry `?` (lista / krotka) albo `:nazwa` (słownik), wiersze jako krotki,
typy `int`, `float`, `str`, `bytes`, `none`; `INSERT` / `UPDATE` / `DELETE` otwierają transakcję, którą zatwierdza
`commit()` (`close()` bez niej wycofuje zmiany; `isolation_level = none` — autocommit). Biblioteka SQLite jest
ładowana z systemu: Windows — `sqlite3.dll` (np. nowsza wersja obok programu), a gdy jej brak, wbudowana
`winsqlite3.dll` (Windows 10+); Linux — `libsqlite3.so.0`; macOS — `libsqlite3.dylib` (`sqlite3.library`,
`sqlite3.sqlite_version`).

```axiom
import sqlite3;
with sqlite3.connect("dane.db") as db {
    db.execute("CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY, nazwa TEXT)");
    db.execute("INSERT INTO t (nazwa) VALUES (?)", ["Ala"]);
}                                            # with: commit (przy wyjątku rollback)
for (id, nazwa) in sqlite3.connect("dane.db").execute("SELECT * FROM t") { print(id, nazwa); }
```

**Strefy czasowe** działają jak w Pythonie: `datetime(..., tzinfo = ZoneInfo("Europe/Warsaw"))` przechowuje czas
ścienny i strefę; `astimezone(tz)` przelicza, a porównania, odejmowanie i `timestamp()` liczą w UTC (daty ze
strefą i bez niej: `==` daje `false`, `<` i `-` — `TypeError`). Dodanie `timedelta` zmienia czas ścienny.
Godzina powtórzona przy cofnięciu zegara ma `fold = 1` dla drugiego wystąpienia; godzina nieistniejąca
(przesunięcie zegara do przodu) używa przesunięcia sprzed zmiany. `fromisoformat` przyjmuje `Z` i `+HH:MM`.
Baza stref pochodzi z `std::chrono::tzdb`: na Windows 10+ z systemowego ICU, na Linux z `/usr/share/zoneinfo`
(wymaga biblioteki C++ z obsługą tzdb, np. GCC 14; w przeciwnym razie `ZoneInfo` zgłasza `NotImplementedError`,
a `timezone` działa).

```axiom
from datetime import datetime, UTC;
from zoneinfo import ZoneInfo;
spotkanie = datetime(2026, 7, 15, 12, 0, tzinfo = ZoneInfo("Europe/Warsaw"));
print(spotkanie.astimezone(ZoneInfo("America/New_York")));   # 2026-07-15 06:00:00-04:00
print(spotkanie.strftime("%H:%M %Z"), spotkanie.astimezone(UTC).isoformat());
```

Planowane: `wss://` i TLS na gniazdach, e-mail,
`unicodedata`, GUI.
