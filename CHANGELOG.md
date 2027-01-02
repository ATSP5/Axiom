# Changelog

## 0.3.2

The first release with prebuilt archives. It includes everything listed under 0.3.1 and 0.3.0.

- Archives for Windows x64, Linux x64 and macOS arm64. The Linux one needs only glibc 2.35 (Ubuntu 22.04, Debian 12 or newer).
- `cp1252` encoding in `encode` and `decode`.
- `tools/install-vscode.ps1` installs the VS Code extension as a package. Before, it copied the folder, which current VS Code
  ignores: `.ax` files opened as plain text. The extension also finds the interpreter when another folder is open.

## 0.3.1

### Security
- `axiom install`, `add` and `update` run git directly, not through a shell. Before, a crafted `git` address in `axiom.toml`,
  also in a dependency of a dependency, could run any command. All earlier versions are affected.
- Package names may contain only letters, digits, `_`, `-` and inner dots. Before, a name with `../` could write or delete
  a directory outside the project.
- Linux and macOS: the body of an HTTPS request is kept in a temporary file that only its owner can read.

## 0.3.0

Not published as a release; its changes are part of 0.3.2.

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
