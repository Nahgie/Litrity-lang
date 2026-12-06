# Litrity

[한국어](README.ko.md) · [A Hands-On Guide to Litrity Basics](docs/language.md)

Litrity is a statically typed language. This repository contains the Windows x64 compiler.

## Run a file

Create a `practice` folder beside `bin` and save this program as `practice\main.lits` in UTF-8.

```text
entry fn main() -> i32
    io.println("Hello, World!");
main end
```

Open PowerShell in the folder containing `bin`.

```powershell
.\bin\litrity.exe check .\practice\main.lits
.\bin\litrity.exe run .\practice\main.lits
```

`check` is silent on success. `run` prints `Hello, World!`.
Reaching `main end` sets the exit code to 0, so the final `return 0;` is optional.

## Build the same program as a project

Save this as `practice.litsproj` beside `main.lits`.

```toml
[project]
name = "practice"
kind = "executable"
entry = "main"
source_root = "."

[build]
target = "vm"
configuration = "release"
```

```powershell
.\bin\litrity.exe build .\practice\practice.litsproj
.\bin\litrity.exe run .\practice\practice.litsproj
```

The build produces `practice\build\release\practice.litb`. Rebuild after editing the source.

For a native `.exe`, set `target = "native"` and build in a shell with CMake, Ninja and a C++23 compiler.
Keep `bin`, `lib` and `share` together. Importing C or C++ headers also requires Clang. [Project settings and native imports](share/litrity/core/docs/PROJECTS.md)

## Third-party data notices

[Unicode](share/litrity/notices/unicode-license.txt) · [IANA time-zone data](share/litrity/notices/tzdata.txt)
