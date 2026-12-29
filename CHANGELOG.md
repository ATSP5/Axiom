# Changelog

## 0.3.0

### Faster
- Most functions and methods now run in a register virtual machine. Programs in `bench/` take about 0.6× CPython 3.14's
  time on average (1.25× in 0.2). `AXIOM_VM=0` turns the machine off.
- `@jit`: inner loops check their indices once, before the loop, so compilers can vectorize them; `//` and `%` by a constant
  are cheaper; calls that pass only numbers cost about 30 ns instead of 325 ns.
- A built-in allocator for small objects; faster `str`, `len`, `abs`, `min`, `max`, `enumerate`, `join`, and `list * n`.

### Fixed
- `dict(x)` accepts classes derived from `dict`, such as `Counter` and `defaultdict`.
- `axiom fmt` keeps matrix rows and query clauses that are aligned with an opening bracket or the right-hand side.
- Tasks whose sleep ended while the program was busy resume in the order of their deadlines.
- `axiom --version` follows the message language.

### Added
- Examples `log_report.ax` and `performance.ax`; `bench/native.ps1` compares `@jit` with C++.
- Prebuilt archives for Windows, Linux and macOS, built by the release workflow.
