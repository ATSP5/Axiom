# Axiom language guide

This is a short description of what works today. The [full specification](spec.md) is in Polish and also covers
planned features. The snippets below run as they are; `# ->` shows what a line prints.

[Syntax](#syntax) · [Variables](#variables-and-scope) · [Types](#types) · [Control flow](#control-flow) ·
[Functions](#functions) · [Classes](#classes-and-data-types) · [Ownership](#ownership-and-dependencies) ·
[Errors](#errors) · [Modules](#modules-and-projects) · [Tasks](#tasks) · [Queries](#queries) ·
[Native code](#native-code) · [GPU](#gpu) · [Tensors](#tensors) · [Matrices](#matrices) · [C libraries](#c-libraries) ·
[Tests](#tests-and-tools) · [Standard library](#standard-library) · [Coming from Python](#coming-from-python)

## Syntax

Braces mark blocks and `;` ends a statement. Line breaks and indentation mean nothing. The `;` before a `}` may be
left out.

```axiom
# a comment
## a documentation comment for the declaration that follows
fun(int) twice(x: int) { return x * 2 }

name = "Ann"; n = 1_000_000;
print(f"Hi {name}, {twice(21)}", 0xFF, 2.5, 3 + 4i, b"\x00a");   # -> Hi Ann, 42 255 2.5 (3+4i) b'\x00a'
print([1, 2], (1, "a"), {"a": 1}, set{1, 2}, {:}, none, true);   # -> [1, 2] (1, 'a') {'a': 1} set{1, 2} {:} none true
print(2 ^ 10, 6 xor 3, 7 // 2, 7 % 3, 1 << 4);                   # -> 1024 5 3 1 16
point = (x = 1, y = 2);                                          # a named tuple
print(point.x, none ?? "default");                               # -> 1 default
```

`^` is a power (`**` also works) and `xor` is the bitwise operator. `{:}` is an empty dictionary.
Comparisons chain: `0 <= i < n`.

## Variables and scope

Assignment creates a variable in the current block, or changes one that already exists in an enclosing block of the same
function. A variable created inside a block is not visible after it. Use `global` or `nonlocal` to change variables
outside the function.

```axiom
const LIMIT = 10;
fun f(data) {
    total = 0;
    for x in data { square = x * x; total += square; }   # `square` exists only inside the loop
    return total;
}
print(f([1, 2, 3]), LIMIT);      # -> 14 10
a, *rest = [1, 2, 3];
print(a, rest);                  # -> 1 [2, 3]
sign = if a > 0 { 1 } else { -1 };
result = do { t = a + 1; t * 2 };   # a block as an expression starts with `do`
print(sign, result);             # -> 1 4
```

## Types

Annotations are optional. When present, they are checked at run time: on assignment, on calls and on return.

| Kind | Types |
|---|---|
| Numbers | `int` (any size), `float`, `i8`–`i64`, `u8`–`u64`, `f32`, `f64`, `complex` |
| Other values | `bool`, `str`, `bytes`, `none`, `dyn` |
| Collections | `List<T>`, `Dict<K, V>`, `Set<T>`, `Tuple<...>`; plain `list`, `dict`, `set` do not check their elements |
| Numeric arrays | `Matrix`, `tensor<T, d1, d2>`, `buffer<T>` (GPU memory) |
| Combinations | `T?` (or `none`), `A \| B` |

```axiom
xs: List<int> = [1, 2];
try { xs.append("three"); } except TypeError as e { print("TypeError"); }   # -> TypeError

class Box<T> {
    item: T;
    con(item: T) { this.item = item; }
    met(Box<U>) map<U>(f) { return Box<U>(f(item)); }
}
fun(T) largest<T>(a: T, b: T) { return a if a > b else b; }
print(Box<int>(5).map<str>(x => f"<{x}>").item, largest(3, 7));             # -> <5> 7
```

Constraints are written `fun f<T: Interface>(...)` or with `where`.

## Control flow

```axiom
for i in 1 to 3 { print(i, end = " "); }           # `to` includes the end
for i in range(0, 3) { print(i, end = " "); }      # `range` does not
for x in 0 to 1 step 0.5 { print(x, end = " "); }
print();                                           # -> 1 2 3 0 1 2 0.0 0.5 1.0

outer: for i in 1 to 3 {
    for j in 1 to 3 { if i * j == 4 { print(i, j); break outer; } }   # -> 2 2
}

fun(str) describe(v) {
    return match v {
        case 0 => "zero",
        case int() if v < 0 => "negative",
        case 1 to 9 => "digit",
        case [head, *_] => f"starts with {head}",
        case _ => "other"
    };
}
print([describe(v) for v in [0, -5, 7, [1, 2], "x"]]);   # -> ['zero', 'negative', 'digit', 'starts with 1', 'other']
```

`while`, `if` / `elif` / `else`, `break`, `continue` and `for ... else` work as in Python. `with` closes a resource, and
`defer f.close();` runs a call when the block ends, also after an exception.

## Functions

The return type goes in parentheses after `fun`. Default values are computed on every call, so `fun f(xs = [])` is
safe. Functions with the same name and different typed parameters are overloads.

```axiom
fun(str) greet(name: str, *, loud: bool = false) {
    text = f"Hello, {name}";
    return text.upper() if loud else text;
}
print(greet("Ann", loud = true));            # -> HELLO, ANN

fun(str) kind(x: int) { return "int"; }
fun(str) kind(x: str) { return "str"; }
print(kind(1), kind("a"));                   # -> int str

add = (a, b) => a + b;                       # also: lambda (a, b) => a + b
fun squares(n: int) { for i in 1 to n { yield i * i; } }
print(add(1, 2), list(squares(4)));          # -> 3 [1, 4, 9, 16]

fun str.shout(n: int = 1) { return this.upper() + "!" * n; }   # adds a method to an existing type
print("hey".shout(2));                       # -> HEY!!
```

## Classes and data types

`con` is the constructor, `met` a method and `fun` a static function. Fields and methods need `this.` only when a
parameter has the same name.

```axiom
class Account {
    private balance: f64 = 0;                 # also: protected, public (the default)
    static opened: int = 0;
    readonly id: int;                         # can be set only in the constructor
    prop owner: str { get; set; } = "?";
    prop funds: f64 => balance;               # computed, read only

    con(id: int) { this.id = id; opened += 1; }
    met deposit(amount: f64) { balance += amount; }
}
class Savings(Account) {
    con(id: int) { super().con(id); }
    met interest(rate: f64) { deposit(funds * rate); }
}
s = Savings(7);
s.deposit(200); s.interest(0.1);
print(s.id, s.funds, Account.opened);         # -> 7 220.0 1

record Point(x: f64, y: f64 = 0.0);           # immutable, compared by value
p = Point(1.0);
print(p with { y = 5.0 }, p == Point(1.0));   # -> Point(x=1.0, y=5.0) true

enum Shape { Circle(f64), Rect(f64, f64) }    # variants carry data
fun(f64) area(s: Shape) {
    return match s { case Shape.Circle(r) => 3.0 * r * r, case Shape.Rect(a, b) => a * b };
}
print(area(Shape.Rect(2, 3)));                # -> 6.0

interface HasArea { met(f64) area(); }        # any class with these methods matches
class Square { met(f64) area() { return 4.0; } }
print(isinstance(Square(), HasArea));         # -> true
```

`struct` is a data type copied by value. A class that extends `Attribute` can be attached with `@` and read through the
`reflect` module.

## Ownership and dependencies

`axiom check` and every module import verify these rules before any statement runs.

- A parameter is only borrowed. A function that changes it must declare `mut`.
- `move` hands a value over, and the caller can no longer use it.
- A function that uses the network, a database, files, processes, environment variables or C code lists them after
  `needs`: `net`, `db`, `fs`, `proc`, `env`, `ffi`. So does every function that calls it.

```axiom
fun add(mut xs: List<int>, x: int) { xs.append(x); }
fun(int) consume(move xs: List<int>) { return len(xs); }
fun save(path: str, text: str) needs fs { with open(path, "w") as f { f.write(text); } }

xs = [1, 2];
add(xs, 3);
print(consume(move xs));     # -> 3
```

`axiom check --fix` adds missing `mut` and `needs`, and `axiom needs file.ax` lists the dependencies. The check follows
aliases stored in fields and collections, but it does not prove memory safety: cases it cannot decide are not reported.

## Errors

```axiom
class OutOfStock(Exception) { }

fun buy(n: int) {
    if n > 3 { raise OutOfStock(f"only 3 left, not {n}"); }
    return n;
}
try { buy(5); }
except OutOfStock as e { print("refused:", e); }     # -> refused: only 3 left, not 5
except (ValueError, TypeError) { raise; }
else { print("bought"); }
finally { print("done"); }                           # -> done
```

The built-in exceptions have the same names and hierarchy as in Python.

## Modules and projects

`import math;`, `import pyplot as plt;`, `from collections import deque;` and `from . import helpers;` work as in Python.
A file runs from top to bottom, and then its `main` function runs if it has one.

`axiom new NAME` creates a project with `axiom.toml`. `axiom add NAME --path DIR` or `--git URL [--tag T]` adds a
dependency, and `axiom.lock` records the exact commits.

## Tasks

```axiom
import tasks;
async fun(int) work(x: int) { await tasks.sleep(0.01); return x * 10; }

jobs = [spawn work(i) for i in 1 to 3];
print(await gather(*jobs));                  # -> [10, 20, 30]

ch = Channel(2);
async fun produce(ch: Channel) { for i in 1 to 3 { await ch.send(i); } ch.close(); }
spawn produce(ch);
print(sum([x for x in ch]));                 # -> 6
```

Tasks take turns on one thread: another task runs while one waits. `Mutex`, `Semaphore`, `tasks.wait_for` and
`tasks.timeout` are available. For work on many cores, use `parallel for` in [native code](#native-code).

## Queries

Anything you can iterate over has query methods, and the query syntax is translated to them. `_` stands for the element.

```axiom
record Person(name: str, city: str, age: int);
people = [Person("Ann", "Oslo", 34), Person("Bob", "Rome", 15), Person("Cid", "Oslo", 52)];

adults = from p in people where p.age >= 18 orderby p.age desc select p.name;
print(adults.to_list());                                           # -> ['Cid', 'Ann']

cities = from p in people group p by p.city into g select (city = g.key, average = g.average(_.age));
for c in cities { print(c.city, c.average); }                      # -> Oslo 43.0
                                                                   # -> Rome 15.0
print(people.where(_.age < 40).select(_.name).to_list(), people.max_by(_.age).name);   # -> ['Ann', 'Bob'] Cid
```

There are also `join`, `let`, `take`, `skip`, `distinct`, `select_many`, `chunk`, `window`, `aggregate`, `to_dict` and
others. `parallel from` and `.par()` are accepted, but in this version they run on one thread.

## Native code

`@jit` compiles a typed function through the system C++ compiler. Without a compiler, or when a function uses something
unsupported, the interpreter runs it; `jit_status(f)` tells you which one was used, and `@jit(strict = true)` makes it an
error.

```axiom
@jit
fun(f64) dot2(x: tensor<f64, ?>, y: tensor<f64, ?>) {
    s = 0.0;
    parallel for i in range(len(x)) reduce(+: s) { s += x[i] * y[i]; }   # runs on many cores
    return s;
}
print(dot2(tensor([1.0, 2.0]), tensor([3.0, 4.0])));    # -> 11.0

@parallel
fun(f64) half(x: f64) { return x / 2; }                 # applied to every element
print(half(tensor([2.0, 4.0])).to_list());              # -> [1.0, 2.0]
```

Supported inside: numbers, `bool`, `Matrix`, `tensor`, `List<f64>`, `List<int>`, loops, conditions, math functions, `assert`,
`raise` and calls to other typed functions. Integers have 64 bits there.

## GPU

A `@cuda` function runs on an NVIDIA card and never on the CPU. Without a card, launching it raises `CudaError`.
You need the NVIDIA driver, and the CUDA Toolkit to compile a kernel for the first time.

```axiom
@cuda
fun scale(x: buffer<f32>, mut y: buffer<f32>, k: f32) {
    i = gpu.global_id();
    if i < len(x) { y[i] = x[i] * k; }
}

if cuda.is_available() {
    x = buffer<f32>([1.0, 2.0, 3.0]);
    y = buffer<f32>(3);
    await cuda.launch(scale, grid = 1, block = 256)(x, y, 2.0);
    assert(y.to_list() == [2.0, 4.0, 6.0]);
}
```

- `grid` is the number of blocks and `block` the number of threads in each; both can be tuples of up to 3 numbers.
- Parameters are numbers, `bool`, `buffer<T>` or `tensor<T, ?, ?>` with `f32`, `f64`, `i32`, `i64` or `u8`.
- `gpu` has `global_id(d)`, `local_id(d)`, `block_id(d)`, `block_size(d)`, `grid_size(d)`, `sync_threads()`,
  `shared<T, N>()`, `atomic_add`, `atomic_min` and `atomic_max`.
- Kernels of one stream run in launch order. `cuda.stream()` creates another stream, and kernels that share data still
  wait for each other.
- An error in a kernel (`IndexError`, `ZeroDivisionError`, `raise`...) reaches you at `await` or when you read the result.
- With several cards, `device = 1` or `x.to(1)` places the data, and the kernel runs where its data are.
- `@cuda(fast = true)` allows faster, less exact math. `@cuda(check = false)` removes index checks.

## Tensors

Arrays with up to 8 dimensions on the CPU or on the card. The same code works on both, and nothing moves between them
unless you call `.to(...)`.

```axiom
a = tensor([[1, 2, 3], [4, 5, 6]]);
print(a.shape, a.sum(axis = 0).to_list(), (a @ a.T).to_list());   # -> (2, 3) [5, 7, 9] [[14, 32], [32, 77]]
row = a[0];
row[:] = 0;                              # a slice is a view, so this changes `a`
print(a.to_list());                      # -> [[0, 0, 0], [4, 5, 6]]
w: tensor<f32, 2, 3> = tensor.ones();    # the shape is checked at run time
print((w * 2 + 1).mean(), w.dtype);      # -> 3.0 f32
```

## Matrices

Two-dimensional matrices follow MATLAB, except that indices start at 0. `*` is the matrix product, and `.*`, `./` and `.^`
work on elements.

```axiom
A = mat[2, 1; 1, 3];
b = mat[3; 5];
print(solve(A, b).T, det(A));            # -> mat[0.8, 1.4] 5.0
print(A[0, 1], A[:, 0].T, (A .* A).sum());   # -> 1.0 mat[2, 1] 15.0
```

Built in: `inv`, `lstsq`, `lu`, `qr`, `chol`, `svd`, `eig`, `polyfit`, `interp1`, `spline`, `integral`, `ode45`, `fzero`,
`fminsearch`, `fft`, `ttest` and more. `pyplot` draws SVG and HTML plots.

## C libraries

```axiom
extern "C" from "libm" { fun(f64) cbrt(x: f64); }
fun main() needs ffi { print(cbrt(27.0)); }   # -> 3.0
```

`import c "header.h";` reads the declarations from a header. The `ffi` module has `alloc`, `free`, `read`, `write` and
`string`.

## Tests and tools

```axiom
test "sorting" { assert(sorted([2, 1]) == [1, 2]); }
test "sorting keeps the length" (xs: List<int>) { assert(len(sorted(xs)) == len(xs)); }
test "remainder" (a: int, b: int in 1 to 100) { assert(0 <= a % b < b); }
```

`axiom test` runs them. A test with parameters runs on 100 random inputs, and a failure is reduced to the smallest input
that still fails. The [README](../README.md#commands) lists the other commands.

Messages are in English. `--lang=pl` or the environment variable `AXIOM_LANG=pl` switches them to Polish.

## Standard library

| Area | Modules |
|---|---|
| Text and data | `re`, `string`, `textwrap`, `json`, `csv`, `toml`, `yaml`, `xml`, `configparser`, `struct`, `pickle`, `base64` |
| Numbers | `math`, `random`, `statistics`, `decimal`, `fractions`, `pyplot` |
| Collections | `collections`, `heapq`, `bisect`, `itertools`, `functools`, `copy` |
| System | `os`, `sys`, `pathlib`, `shutil`, `glob`, `tempfile`, `subprocess`, `time`, `datetime`, `zoneinfo`, `logging`, `argparse` |
| Network and storage | `http`, `websocket`, `socket`, `sqlite3`, `zlib`, `gzip`, `zipfile`, `tarfile` |
| Security | `hashlib`, `hmac`, `secrets`, `uuid` |
| Language | `tasks`, `reflect`, `ffi` |

These modules resemble Python's but cover only part of them. Regular expressions use the ECMAScript syntax.

## Coming from Python

| Python | Axiom |
|---|---|
| indentation, `:` | `{ }`, and `;` after a statement |
| `def f(x) -> int:` | `fun(int) f(x) { }` |
| `def m(self):`, `self.x` | `met m() { }`, `x` or `this.x` |
| `def __init__(self):` | `con() { }` |
| `super().__init__(a)` | `super().con(a)` |
| `@property` | `prop x: T { get { } set { } }` |
| `None`, `True`, `False` | `none`, `true`, `false` |
| `{}` | `{:}` |
| `lambda x: x * 2` | `x => x * 2` |
| `a ** b`, `a ^ b` | `a ^ b`, `a xor b` |
| `range(1, n + 1)` | `1 to n` |
| a docstring | `##` comments before the declaration |

`axiom migrate file.py` converts Python code, and `axiom migrate file.m` converts MATLAB / Octave. Both list the places that need
manual work.
